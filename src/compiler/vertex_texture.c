// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Vertex texture reads the texture unit does not make alone, rewritten in USE before the link
 * (docs/internals/compiler/vertex.md#expanded-reads). The arithmetic is that of fs_emit.c for the
 * same form, so that both stages read the same values from the same words. */
#include "sgx535_fs.h"
#include "sgx535_vertex_nir.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

enum { NONE = 0xffffu };

struct expander {
    const struct sgx535_vertex_nir_program *in;
    struct sgx535_vertex_nir_program *out;
    const struct sgx535_vertex_sampler *forms;
    struct sgx535_vertex_source *map;          /* each old value's source in OUT */
    struct sgx535_vertex_source (*channel)[4]; /* an expanded read's GL R, G, B, A */
    uint16_t *start;                           /* each one's first new one, then the end */
    uint8_t uniform;                           /* the read being expanded */
    uint16_t unit;                             /* its TEXTURE constants, the first */
    const bool *fetch;                         /* IN's constants read from the draw's copy */
    uint16_t sa[SGX535_VERTEX_CONSTANTS];      /* IN's other constants in OUT */
    uint16_t lane[SGX535_VERTEX_CONSTANTS];    /* the fetched ones' values in this block, or NONE */
    bool ok;
    bool full; /* not OK for want of SA registers */
};

static struct sgx535_vertex_source value(uint32_t i)
{
    return (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, (uint16_t)i};
}
static struct sgx535_vertex_source negated(struct sgx535_vertex_source s)
{
    s.negate ^= 1u;
    return s;
}
static struct sgx535_vertex_source absolute(struct sgx535_vertex_source s)
{
    s.absolute = 1u, s.negate = 0u;
    return s;
}

static struct sgx535_vertex_source op(struct expander *x, uint8_t opcode, uint8_t condition,
                                      struct sgx535_vertex_source a, struct sgx535_vertex_source b,
                                      struct sgx535_vertex_source c, struct sgx535_vertex_source d)
{
    struct sgx535_vertex_nir_program *p = x->out;
    if (!x->ok || p->count >= SGX535_VERTEX_MAX_INSTRUCTIONS) {
        x->ok = false;
        return value(0);
    }
    p->instruction[p->count] = (struct sgx535_vertex_instruction){.opcode = opcode,
                                                                  .output = -1,
                                                                  .source = {a, b, c, d},
                                                                  .condition = condition,
                                                                  .uniform = x->uniform};
    return value(p->count++);
}
static const struct sgx535_vertex_source none;
static struct sgx535_vertex_source op1(struct expander *x, uint8_t opcode,
                                       struct sgx535_vertex_source a)
{
    return op(x, opcode, 0, a, none, none, none);
}
static struct sgx535_vertex_source op3(struct expander *x, uint8_t opcode,
                                       struct sgx535_vertex_source a, struct sgx535_vertex_source b,
                                       struct sgx535_vertex_source c)
{
    return op(x, opcode, 0, a, b, c, none);
}

static void no_register(struct expander *x)
{
    x->full |= x->ok;
    x->ok = false;
}
static struct sgx535_vertex_source constant(struct expander *x, uint32_t kind, uint32_t v)
{
    struct sgx535_vertex_nir_program *p = x->out;
    const struct sgx535_vertex_constant want = {kind, v};
    uint32_t k = 1;
    while (k < p->constant_count && memcmp(&p->constant[k], &want, sizeof(want)))
        k++;
    if (k == p->constant_count && k < SGX535_VERTEX_CONSTANTS)
        p->constant[p->constant_count++] = want;
    else if (k == p->constant_count)
        no_register(x), k = 0;
    return (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)k};
}
static struct sgx535_vertex_source literal(struct expander *x, float f)
{
    uint32_t bits;
    memcpy(&bits, &f, sizeof(bits));
    return f == 0.0f && !(bits >> 31)
               ? (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)x->out->zero}
           : f == 1.0f
               ? (struct sgx535_vertex_source){SGX535_VERTEX_CONSTANT, 0, 0, (uint16_t)x->out->one}
               : constant(x, SGX535_VERTEX_LITERAL, bits);
}
/* A fragment-stage constant of a sampler's texture, which the draw fills. */
static struct sgx535_vertex_source state(struct expander *x, uint32_t fs_kind, uint32_t v)
{
    return constant(x, SGX535_VERTEX_STATE, fs_kind << 16 | v);
}
/* The first of three consecutive state words (FIRST | 0, 1, 2) of KIND. The first three a unit's
 * reads ask for take the place of its TEXTURE constants, which nothing reads any more: every read
 * of the unit is expanded. */
static uint16_t words(struct expander *x, uint32_t fs_kind, uint32_t first)
{
    struct sgx535_vertex_nir_program *p = x->out;
    const uint32_t base = fs_kind << 16 | first;
    for (uint32_t k = 1; k + 2u < p->constant_count; k++)
        if (p->constant[k].kind == SGX535_VERTEX_STATE && p->constant[k].value == base &&
            p->constant[k + 1u].kind == SGX535_VERTEX_STATE &&
            p->constant[k + 1u].value == (base | 1u) &&
            p->constant[k + 2u].kind == SGX535_VERTEX_STATE &&
            p->constant[k + 2u].value == (base | 2u))
            return (uint16_t)k;
    uint32_t at = x->unit;
    if (p->constant[at].kind != SGX535_VERTEX_TEXTURE) {
        at = p->constant_count;
        if (at + 3u > SGX535_VERTEX_CONSTANTS) {
            no_register(x);
            return 1;
        }
        p->constant_count += 3u;
    }
    for (uint32_t w = 0; w < 3u; w++)
        p->constant[at + w] = (struct sgx535_vertex_constant){SGX535_VERTEX_STATE, base | w};
    return (uint16_t)at;
}

static struct sgx535_vertex_source add(struct expander *x, struct sgx535_vertex_source a,
                                       struct sgx535_vertex_source b)
{
    return op3(x, SGX535_VERTEX_MAD, a, literal(x, 1.0f), b);
}
static struct sgx535_vertex_source mul(struct expander *x, struct sgx535_vertex_source a,
                                       struct sgx535_vertex_source b)
{
    return op3(x, SGX535_VERTEX_MAD, a, b, literal(x, 0.0f));
}
/* FRC gives 0 - floor(A). */
static struct sgx535_vertex_source floor_of(struct expander *x, struct sgx535_vertex_source a)
{
    return negated(op3(x, SGX535_VERTEX_FRC, literal(x, 0.0f), a, none));
}
static struct sgx535_vertex_source fract(struct expander *x, struct sgx535_vertex_source a)
{
    return op3(x, SGX535_VERTEX_FRC, a, a, none);
}
/* A + (B - A) T */
static struct sgx535_vertex_source mix(struct expander *x, struct sgx535_vertex_source a,
                                       struct sgx535_vertex_source b, struct sgx535_vertex_source t)
{
    return op3(x, SGX535_VERTEX_MAD, add(x, b, negated(a)), t, a);
}
static struct sgx535_vertex_source select_if(struct expander *x, uint8_t test,
                                             struct sgx535_vertex_source c,
                                             struct sgx535_vertex_source yes,
                                             struct sgx535_vertex_source no)
{
    return op(x, SGX535_VERTEX_SELECT, SGX535_VERTEX_SELECT_IF(test), c, yes, no, none);
}
/* A value without modifiers, as a CHANNEL's readers need, never a constant. */
static struct sgx535_vertex_source held(struct expander *x, struct sgx535_vertex_source s)
{
    if (s.negate || s.absolute) /* a MOV takes no modifier */
        return mul(x, s, literal(x, 1.0f));
    return s.kind == SGX535_VERTEX_VALUE ? s : op1(x, SGX535_VERTEX_MOV, s);
}

/* HW and BORDER pass C: the unit clamps to the edge, and the border is chosen after the read. */
static struct sgx535_vertex_source wrap(struct expander *x, struct sgx535_vertex_source c,
                                        uint8_t mode)
{
    switch (mode) {
    case SGX535_VERTEX_WRAP_REPEAT:
        return fract(x, c);
    case SGX535_VERTEX_WRAP_MIRRORED: {
        const struct sgx535_vertex_source t = fract(x, mul(x, c, literal(x, 0.5f)));
        const struct sgx535_vertex_source d =
            op3(x, SGX535_VERTEX_MAD, t, literal(x, 2.0f), literal(x, -1.0f));
        return op3(x, SGX535_VERTEX_MAD, absolute(d), literal(x, -1.0f), literal(x, 1.0f));
    }
    case SGX535_VERTEX_WRAP_CLAMP:
        return op3(x, SGX535_VERTEX_MIN, op3(x, SGX535_VERTEX_MAX, c, literal(x, 0.0f), none),
                   literal(x, 1.0f), none);
    default:
        return c;
    }
}

/* Whether axis K takes the border colour outside [0, 1], GL_CLAMP under a bilinear read only. A
 * level chain's reads take their filter from min_linear and mag_linear, not from the form's
 * linear. */
static bool border_axis(const struct sgx535_vertex_sampler *f, unsigned k, bool linear)
{
    return f->wrap[k] == SGX535_VERTEX_WRAP_BORDER ||
           (linear && f->wrap[k] == SGX535_VERTEX_WRAP_CLAMP);
}

/* On a bordered axis K raises OUTSIDE where C is outside [0, 1): floor(c) != 0. Returns whether K
 * is one. */
static bool outside_axis(struct expander *x, const struct sgx535_vertex_sampler *f, unsigned k,
                         struct sgx535_vertex_source c, struct sgx535_vertex_source *outside)
{
    if (!border_axis(f, k, f->linear))
        return false;
    *outside = op3(x, SGX535_VERTEX_MAX, *outside, absolute(floor_of(x, c)), none);
    return true;
}

/* GL's channel CH (0-3; 4 zero, 5 one) of the texels TEXEL (one per plane); a channel the class
 * lacks is 0, alpha 1. */
static struct sgx535_vertex_source decode(struct expander *x, uint8_t texel_class,
                                          const struct sgx535_vertex_source *texel, unsigned ch)
{
    static const uint8_t bgra[4] = {2, 1, 0, 3}, count[] = {4, 1, 2, 1, 1, 4, 4, 1};
    if (ch >= count[texel_class])
        return held(x, literal(x, ch == 3u || ch == 5u ? 1.0f : 0.0f));
    switch (texel_class) {
    case SGX535_VERTEX_TEXEL_U8X4:
        return op1(x, SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_U8_UNORM, bgra[ch]), texel[0]);
    case SGX535_VERTEX_TEXEL_U8:
    case SGX535_VERTEX_TEXEL_U88:
        return op1(x, SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_U8_UNORM, ch), texel[0]);
    case SGX535_VERTEX_TEXEL_U16:
        return op1(x, SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_U16_UNORM, 0u), texel[0]);
    case SGX535_VERTEX_TEXEL_F32:
        return op1(x, SGX535_VERTEX_MOV, texel[0]);
    case SGX535_VERTEX_TEXEL_F16X4:
        return op(x, SGX535_VERTEX_UNPACK_F16, (uint8_t)(ch % 2u), texel[ch / 2u], none, none,
                  none);
    case SGX535_VERTEX_TEXEL_F32X4:
        return op1(x, SGX535_VERTEX_MOV, texel[ch]);
    default: { /* D24S8: (b2 65536 + b1 256 + b0) / (2^24 - 1), each byte unpacked as b / 255 */
        struct sgx535_vertex_source d = literal(x, 0.0f);
        for (unsigned b = 0; b < 3u; b++)
            d = op3(x, SGX535_VERTEX_MAD,
                    op1(x, SGX535_VERTEX_UNPACK_OP(SGX535_VERTEX_U8_UNORM, b), texel[0]),
                    literal(x, (float)(255.0 * (double)(1u << (8u * b)) / 16777215.0)), d);
        return d;
    }
    }
}

/* c < 0.04045 ? c / 12.92 : ((c + 0.055) / 1.055)^2.4 (IEC 61966-2-1), the power as exp2(2.4
 * log2). */
static struct sgx535_vertex_source srgb(struct expander *x, struct sgx535_vertex_source c)
{
    const struct sgx535_vertex_source scaled =
        op3(x, SGX535_VERTEX_MAD, c, literal(x, (float)(1.0 / 1.055)),
            literal(x, (float)(0.055 / 1.055)));
    const struct sgx535_vertex_source power =
        op1(x, SGX535_VERTEX_EXP, mul(x, op1(x, SGX535_VERTEX_LOG, scaled), literal(x, 2.4f)));
    return select_if(x, SGX535_VERTEX_LT, add(x, c, literal(x, -0.04045f)),
                     mul(x, c, literal(x, (float)(1.0 / 12.92))), power);
}

static unsigned planes(uint8_t texel_class)
{
    return texel_class == SGX535_VERTEX_TEXEL_F32X4   ? 4u
           : texel_class == SGX535_VERTEX_TEXEL_F16X4 ? 2u
                                                      : 1u;
}

/* Where one level's reads take their words and sizes from: fragment-stage constant kinds and
 * values, to which a plane adds plane << 2 and an axis itself. A padded volume's level has its
 * sizes MADE in USE (SIZE) and each coordinate MAPPED into its stored texels (AT, LO, HI). */
struct level {
    uint32_t words, word_base, sizes, size_base;
    bool made, mapped;
    struct sgx535_vertex_source size[3], at[3], lo[3], hi[3];
};

/* Every plane of one read through level L, decoded into GL's four channels before the swizzle. */
static void read_planes(struct expander *x, const struct sgx535_vertex_sampler *f,
                        const struct level *l, const struct sgx535_vertex_source *c,
                        struct sgx535_vertex_source lod, struct sgx535_vertex_source out[4])
{
    struct sgx535_vertex_source texel[4];
    const bool three = f->target != SGX535_VERTEX_TARGET_2D;
    for (unsigned p = 0; p < planes(f->texel); p++) {
        const uint16_t target = words(x, l->words, l->word_base | p << 2);
        texel[p] = three ? op(x, SGX535_VERTEX_SAMPLE_CUBE, 0, c[0], c[1], c[2], lod)
                         : op(x, SGX535_VERTEX_SAMPLE, 0, c[0], c[1], lod, none);
        if (x->ok)
            x->out->instruction[texel[p].index].target = target;
    }
    for (unsigned ch = 0; ch < 4u; ch++) {
        out[ch] = decode(x, f->texel, texel, ch);
        /* the colour channels a class holds: U8X4's R, G, B; U8's and U88's first */
        if (f->decode && (f->texel == SGX535_VERTEX_TEXEL_U8X4 ? ch < 3u : ch == 0u))
            out[ch] = srgb(x, out[ch]);
    }
}

/* The view's swizzle is applied in the constant. */
static struct sgx535_vertex_source border(struct expander *x, uint32_t sampler, unsigned c)
{
    return state(x, SGX535_FS_CONSTANT_BORDER, sampler << 2 | c);
}

static struct sgx535_vertex_source swizzled(struct expander *x,
                                            const struct sgx535_vertex_sampler *f,
                                            const struct sgx535_vertex_source ch[4], unsigned c)
{
    const unsigned s = f->swizzle[c];
    if (s == SGX535_FS_SWIZZLE_ZERO || s == SGX535_FS_SWIZZLE_ONE)
        return held(x, literal(x, s == SGX535_FS_SWIZZLE_ONE ? 1.0f : 0.0f));
    return ch[s ? s - 1u : c];
}

/* GL's channels CH after the swizzle, from RAW before it; the border colour where OUTSIDE is
 * nonzero. A compared read's RAW becomes the pass, 0, 0, 1. Outside, its depth is the border
 * colour's R (GL 4.6 8.14.2), found in the BORDER constant of a channel that reads R, as those
 * constants are swizzled. */
static void channels(struct expander *x, uint32_t sampler, const struct sgx535_vertex_sampler *f,
                     struct sgx535_vertex_source raw[4], bool bordered,
                     struct sgx535_vertex_source outside, struct sgx535_vertex_source ref,
                     struct sgx535_vertex_source ch[4])
{
    static const uint8_t test[8] = {0,
                                    SGX535_VERTEX_LT,
                                    SGX535_VERTEX_EQ,
                                    SGX535_VERTEX_LE,
                                    SGX535_VERTEX_GT,
                                    SGX535_VERTEX_NE,
                                    SGX535_VERTEX_GE,
                                    0};
    if (f->compare) {
        const unsigned func = f->compare - 1u;
        for (unsigned c = 0; bordered && c < 4u; c++)
            if (f->swizzle[c] == SGX535_FS_SWIZZLE_SAME ? c == 0u
                                                        : f->swizzle[c] == SGX535_FS_SWIZZLE_R) {
                raw[0] = select_if(x, SGX535_VERTEX_NE, outside, border(x, sampler, c), raw[0]);
                break;
            }
        raw[0] = func == 0u || func == 7u ? held(x, literal(x, func ? 1.0f : 0.0f))
                                          : select_if(x, test[func], add(x, ref, negated(raw[0])),
                                                      literal(x, 1.0f), literal(x, 0.0f));
        raw[1] = raw[2] = held(x, literal(x, 0.0f));
        raw[3] = held(x, literal(x, 1.0f));
    }
    for (unsigned g = 0; g < 4u; g++) {
        ch[g] = swizzled(x, f, raw, g);
        if (bordered && !f->compare)
            ch[g] = select_if(x, SGX535_VERTEX_NE, outside, border(x, sampler, g), ch[g]);
    }
}

static struct sgx535_vertex_source level_size(struct expander *x, const struct level *l, unsigned k)
{
    return l->made ? l->size[k] : state(x, l->sizes, l->size_base + k);
}

/* A padded volume's coordinate is mapped into its stored texels, clamped to its first and last
 * logical centre. */
static struct sgx535_vertex_source mapped(struct expander *x, const struct level *l, unsigned k,
                                          struct sgx535_vertex_source c)
{
    if (!l->mapped)
        return c;
    return op3(x, SGX535_VERTEX_MIN, op3(x, SGX535_VERTEX_MAX, mul(x, c, l->at[k]), l->lo[k], none),
               l->hi[k], none);
}

/* GL's channels CH after the swizzle of one nearest or bilinear read of level L at IN. */
static void filtered(struct expander *x, uint32_t sampler, const struct sgx535_vertex_sampler *f,
                     const struct level *l, bool linear, const struct sgx535_vertex_source *in,
                     struct sgx535_vertex_source lod, struct sgx535_vertex_source ref,
                     struct sgx535_vertex_source ch[4])
{
    const unsigned dims = f->target == SGX535_VERTEX_TARGET_2D ? 2u : 3u;
    struct sgx535_vertex_source c[3], raw[4];
    for (unsigned k = 0; k < dims; k++)
        c[k] = in[k];
    if (!linear) {
        struct sgx535_vertex_source outside = literal(x, 0.0f);
        bool bordered = false;
        for (unsigned k = 0; k < dims && f->target != SGX535_VERTEX_TARGET_CUBE; k++) {
            bordered |= outside_axis(x, f, k, c[k], &outside);
            c[k] = mapped(x, l, k, wrap(x, c[k], f->wrap[k]));
            if (f->bias && k < 2u)
                c[k] = op3(x, SGX535_VERTEX_MAD, c[k],
                           state(x, SGX535_FS_CONSTANT_APRON, sampler << 2 | k << 1 | 0u),
                           state(x, SGX535_FS_CONSTANT_APRON, sampler << 2 | k << 1 | 1u));
        }
        read_planes(x, f, l, c, lod, raw);
        channels(x, sampler, f, raw, bordered, outside, ref, ch);
        return;
    }
    /* the texel centres around (u w - 1/2, v h - 1/2), in a volume also r d - 1/2 */
    struct sgx535_vertex_source base[3], frac[3], step[3];
    for (unsigned k = 0; k < dims; k++) {
        const struct sgx535_vertex_source size = level_size(x, l, k);
        struct sgx535_vertex_source u = c[k];
        if (f->wrap[k] == SGX535_VERTEX_WRAP_CLAMP) /* GL_CLAMP: clamped first, then bordered */
            u = wrap(x, u, SGX535_VERTEX_WRAP_CLAMP);
        const struct sgx535_vertex_source t = op3(x, SGX535_VERTEX_MAD, u, size, literal(x, -0.5f));
        const struct sgx535_vertex_source t0 = floor_of(x, t);
        frac[k] = add(x, t, negated(t0));
        step[k] = op1(x, SGX535_VERTEX_RCP, size);
        /* the first tap's centre: (floor(t) + 1/2) / size */
        base[k] =
            op3(x, SGX535_VERTEX_MAD, add(x, t0, literal(x, 0.5f)), step[k], literal(x, 0.0f));
    }
    /* each pair of taps folds as soon as both are read, so at most DIMS + 1 taps' channels are
     * live */
    /* made once for the taps that share them */
    struct sgx535_vertex_source side[3][2], flag[3][2];
    for (unsigned k = 0; k < dims; k++)
        for (unsigned j = 0; j < 2u; j++) {
            const struct sgx535_vertex_source t = j ? add(x, base[k], step[k]) : base[k];
            flag[k][j] = border_axis(f, k, true) ? absolute(floor_of(x, t)) : none;
            side[k][j] = mapped(
                x, l, k,
                wrap(x, t,
                     f->wrap[k] == SGX535_VERTEX_WRAP_CLAMP ? SGX535_VERTEX_WRAP_HW : f->wrap[k]));
        }
    struct sgx535_vertex_source stack[4][4];
    unsigned top = 0;
    for (unsigned n = 0; n < 1u << dims; n++) {
        struct sgx535_vertex_source tc[3], outside = literal(x, 0.0f);
        bool bordered = false;
        for (unsigned k = 0; k < dims; k++) {
            tc[k] = side[k][n >> k & 1u];
            if (border_axis(f, k, true)) {
                outside = bordered ? op3(x, SGX535_VERTEX_MAX, outside, flag[k][n >> k & 1u], none)
                                   : flag[k][n >> k & 1u];
                bordered = true;
            }
        }
        read_planes(x, f, l, tc, literal(x, 0.0f), raw);
        channels(x, sampler, f, raw, bordered, outside, ref, stack[top++]);
        for (unsigned m = n, k = 0; m & 1u; m >>= 1, k++, top--)
            for (unsigned g = 0; g < 4u; g++)
                stack[top - 2u][g] = mix(x, stack[top - 2u][g], stack[top - 1u][g], frac[k]);
    }
    memcpy(ch, stack[0], sizeof(stack[0]));
}

/* GL's lambda: LOD plus the bias within its limit, clamped to [MIN_LOD, MAX_LOD] (LOD). */
static struct sgx535_vertex_source lambda_of(struct expander *x, uint32_t sampler,
                                             struct sgx535_vertex_source lod)
{
    const struct sgx535_vertex_source limit = state(x, SGX535_FS_CONSTANT_LOD, sampler << 2 | 3u);
    struct sgx535_vertex_source bias = state(x, SGX535_FS_CONSTANT_LOD, sampler << 2);
    bias = op3(x, SGX535_VERTEX_MIN, op3(x, SGX535_VERTEX_MAX, bias, negated(limit), none), limit,
               none);
    lod = add(x, lod, bias);
    lod = op3(x, SGX535_VERTEX_MAX, lod, state(x, SGX535_FS_CONSTANT_LOD, sampler << 2 | 1u), none);
    return op3(x, SGX535_VERTEX_MIN, lod, state(x, SGX535_FS_CONSTANT_LOD, sampler << 2 | 2u),
               none);
}

/* Level K's words and sizes. A padded volume's are N_k = max(floor(N 2^-k), 1) and 1 / P_k =
 * min(2^k / P, 1) per axis, from the first level's logical size N and 1 / P. */
static struct level chain_level(struct expander *x, uint32_t sampler,
                                const struct sgx535_vertex_sampler *f, unsigned k)
{
    struct level l = {.words = f->levels > 1u ? SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL
                               : f->decode    ? SGX535_FS_CONSTANT_TEXTURE_DECODE
                                              : SGX535_FS_CONSTANT_TEXTURE,
                      .word_base = f->levels > 1u ? sampler << 8 | k << 4 : sampler << 4,
                      .sizes = f->levels == 1u ? SGX535_FS_CONSTANT_TEXSIZE
                                               : SGX535_FS_CONSTANT_LEVEL_SIZE,
                      .size_base = f->levels > 1u ? sampler << 8 | k << 1 : sampler << 2};
    if (!f->volume)
        return l;
    l.made = l.mapped = true;
    for (unsigned a = 0; a < 3u; a++) {
        const struct sgx535_vertex_source n = state(x, SGX535_FS_CONSTANT_TEXSIZE,
                                                    sampler << 2 | a),
                                          inverse = state(x, SGX535_FS_CONSTANT_VOLUME_SCALE,
                                                          sampler << 4 | a << 2 | 3u);
        const struct sgx535_vertex_source scaled = mul(x, n, literal(x, ldexpf(1.0f, -(int)k)));
        l.size[a] = op3(x, SGX535_VERTEX_MAX, floor_of(x, scaled), literal(x, 1.0f), none);
        const struct sgx535_vertex_source rcp =
            op3(x, SGX535_VERTEX_MIN, mul(x, inverse, literal(x, ldexpf(1.0f, (int)k))),
                literal(x, 1.0f), none);
        l.at[a] = mul(x, l.size[a], rcp);
        l.lo[a] = mul(x, rcp, literal(x, 0.5f));
        l.hi[a] = add(x, l.at[a], negated(l.lo[a]));
    }
    return l;
}

/* The minification filter at level 0 alone, at GL's nearest level (lambda > k - 1/2 reads level k)
 * or over the two levels about lambda (each weighted max(0, 1 - |lambda - k|)); the magnification
 * filter at level 0 where lambda <= the cutoff. */
static void levels_read(struct expander *x, uint32_t sampler, const struct sgx535_vertex_sampler *f,
                        const struct sgx535_vertex_source *c, struct sgx535_vertex_source lambda,
                        struct sgx535_vertex_source ref, struct sgx535_vertex_source out[4])
{
    const unsigned levels = f->mip ? f->levels : 1u;
    struct sgx535_vertex_source v[4], level[4];
    const struct sgx535_vertex_source zero = literal(x, 0.0f);
    const struct sgx535_vertex_source clamped =
        op3(x, SGX535_VERTEX_MIN, op3(x, SGX535_VERTEX_MAX, lambda, zero, none),
            literal(x, (float)(levels - 1u)), none);
    for (unsigned k = 0; k < levels; k++) {
        const struct level l = chain_level(x, sampler, f, k);
        filtered(x, sampler, f, &l, f->min_linear, c, zero, ref, level);
        if (f->mip == 2u) { /* the level's weight */
            const struct sgx535_vertex_source w = op3(
                x, SGX535_VERTEX_MAX,
                add(x, literal(x, 1.0f), negated(absolute(add(x, clamped, literal(x, -(float)k))))),
                zero, none);
            for (unsigned g = 0; g < 4u; g++)
                v[g] = k ? op3(x, SGX535_VERTEX_MAD, level[g], w, v[g]) : mul(x, level[g], w);
        } else {
            for (unsigned g = 0; g < 4u; g++)
                v[g] = k ? select_if(x, SGX535_VERTEX_GT,
                                     add(x, lambda, literal(x, 0.5f - (float)k)), level[g], v[g])
                         : level[g];
        }
    }
    if (f->mag_linear != f->min_linear) {
        const struct level l = chain_level(x, sampler, f, 0);
        const float cutoff = f->lod_cutoff ? 0.5f : 0.0f; /* of one level too */
        filtered(x, sampler, f, &l, f->mag_linear, c, zero, ref, level);
        for (unsigned g = 0; g < 4u; g++)
            v[g] =
                select_if(x, SGX535_VERTEX_LE, add(x, lambda, literal(x, -cutoff)), level[g], v[g]);
    }
    memcpy(out, v, sizeof(v));
}

/* A padded cube's read, as padded_face() and padded_coordinates() in fs_emit.c: the face by Mesa's
 * rule (Z ahead of Y ahead of X), then each in-face coordinate w = sc / |ma| into the level's
 * logical texels: v = clamp(w N / 2, -(N - 1) / 2, (N - 1) / 2), w' = v 2 / P + (N / P - 1). */
static void cube_read(struct expander *x, uint32_t sampler, const struct sgx535_vertex_sampler *f,
                      const struct sgx535_vertex_source *d, struct sgx535_vertex_source lod,
                      struct sgx535_vertex_source lambda, struct sgx535_vertex_source ch[4])
{
    const struct sgx535_vertex_source zero = literal(x, 0.0f), one = literal(x, 1.0f);
    const bool chain = f->cube == SGX535_FS_PADDED_CHAIN || f->cube == SGX535_FS_PADDED_POT_BASE;
    const unsigned first = f->cube == SGX535_FS_PADDED_POT_BASE ? f->cube_first : 0u,
                   last = chain && f->mip ? f->cube_levels - 1u : first;
    struct sgx535_vertex_source n = state(x, SGX535_FS_CONSTANT_CUBE_SCALE,
                                          sampler << 5 | first << 1),
                                two_p = state(x, SGX535_FS_CONSTANT_CUBE_SCALE,
                                              sampler << 5 | first << 1 | 1u);
    if (f->cube_levels > 16u || last >= 16u ||
        (f->cube == SGX535_FS_PADDED_POT_BASE && first > last)) {
        x->ok = false;
        return;
    }
    if (chain) { /* GL's nearest level: lambda > k - 1/2 reads level first + k */
        lod = literal(x, (float)first);
        for (unsigned k = first + 1u; k <= last; k++) {
            const struct sgx535_vertex_source t =
                add(x, lambda, literal(x, 0.5f - (float)(k - first)));
            n = select_if(x, SGX535_VERTEX_GT, t,
                          state(x, SGX535_FS_CONSTANT_CUBE_SCALE, sampler << 5 | k << 1), n);
            two_p = select_if(x, SGX535_VERTEX_GT, t,
                              state(x, SGX535_FS_CONSTANT_CUBE_SCALE, sampler << 5 | k << 1 | 1u),
                              two_p);
            lod = select_if(x, SGX535_VERTEX_GT, t, literal(x, (float)k), lod);
        }
    }
    const struct sgx535_vertex_source ty =
        add(x, absolute(d[1]),
            negated(op3(x, SGX535_VERTEX_MAX, absolute(d[0]), absolute(d[2]), none)));
    const struct sgx535_vertex_source tz =
        add(x, absolute(d[2]),
            negated(op3(x, SGX535_VERTEX_MAX, absolute(d[0]), absolute(d[1]), none)));
    struct sgx535_vertex_source mask[3];
    mask[2] = select_if(x, SGX535_VERTEX_GE, tz, one, zero);
    mask[1] =
        select_if(x, SGX535_VERTEX_GE, tz, zero, select_if(x, SGX535_VERTEX_GE, ty, one, zero));
    mask[0] = add(x, one, negated(add(x, mask[1], mask[2])));
    const struct sgx535_vertex_source major =
        select_if(x, SGX535_VERTEX_GE, tz, d[2], select_if(x, SGX535_VERTEX_GE, ty, d[1], d[0]));
    const struct sgx535_vertex_source sign =
        select_if(x, SGX535_VERTEX_LT, major, literal(x, -1.0f), one);
    const struct sgx535_vertex_source h = mul(x, n, literal(x, 0.5f));
    const struct sgx535_vertex_source rho = mul(x, h, absolute(op1(x, SGX535_VERTEX_RCP, major)));
    const struct sgx535_vertex_source q =
        op3(x, SGX535_VERTEX_MAD, n, literal(x, 0.5f), literal(x, -0.5f));
    const struct sgx535_vertex_source k = op3(x, SGX535_VERTEX_MAD, h, two_p, literal(x, -1.0f));
    /* an in-face axis' sign: y's -1, x's -1 only on -Z, z's +X -1, -X +1, +Y +1, -Y -1 */
    const struct sgx535_vertex_source sigma[3] = {
        op3(x, SGX535_VERTEX_MAD, mask[2], add(x, sign, literal(x, -1.0f)), one), literal(x, -1.0f),
        mul(x, sign, add(x, mask[1], negated(mask[0])))};
    struct sgx535_vertex_source c[3], raw[4];
    for (unsigned a = 0; a < 3u; a++) {
        struct sgx535_vertex_source v = mul(x, d[a], mul(x, rho, sigma[a]));
        v = op3(x, SGX535_VERTEX_MIN, op3(x, SGX535_VERTEX_MAX, v, negated(q), none), q, none);
        v = mul(x, op3(x, SGX535_VERTEX_MAD, v, two_p, k), sigma[a]);
        c[a] = select_if(x, SGX535_VERTEX_NE, mask[a], sign, v);
    }
    /* an sRGB cube reads its storage words; read_planes() decodes */
    const struct level texture = {.words = f->decode ? SGX535_FS_CONSTANT_TEXTURE_DECODE
                                                     : SGX535_FS_CONSTANT_TEXTURE,
                                  .word_base = sampler << 4};
    read_planes(x, f, &texture, c, lod, raw);
    channels(x, sampler, f, raw, false, zero, none, ch);
}

/* IN's fetched constant K: its CB0 dword from the draw's copy. A block loads each vec4 once, with
 * every dword of it that is fetched. */
static struct sgx535_vertex_source fetched(struct expander *x, uint32_t k)
{
    const struct sgx535_vertex_constant *c = x->in->constant;
    const uint32_t group = c[k].value / 4u;
    if (x->lane[k] == NONE) {
        x->uniform = 0; /* a fetch skips the invalid instances */
        const struct sgx535_vertex_source index = op1(x, SGX535_VERTEX_INDEX, none);
        x->out->instruction[index.index].target = (uint16_t)(4u * group + x->in->memory_words);
        const struct sgx535_vertex_source quad =
            op3(x, SGX535_VERTEX_LOAD4, index, constant(x, SGX535_VERTEX_CB0_MASK, 0), none);
        for (uint32_t j = 0; j < x->in->constant_count; j++)
            if (x->fetch[j] && c[j].value / 4u == group) {
                x->lane[j] = op(x, SGX535_VERTEX_LOAD_LANE, (uint8_t)(c[j].value & 3u), quad, none,
                                none, none)
                                 .index;
                x->out->cb0_words =
                    c[j].value >= x->out->cb0_words ? c[j].value + 1u : x->out->cb0_words;
            }
    }
    return value(x->lane[k]);
}
/* S of IN in OUT. A value that is not in OUT has the index NONE. */
static struct sgx535_vertex_source moved(struct expander *x, struct sgx535_vertex_source s)
{
    struct sgx535_vertex_source m = s;
    if (s.kind == SGX535_VERTEX_VALUE)
        m = x->map[s.index];
    else if (s.kind == SGX535_VERTEX_CONSTANT)
        m = x->fetch[s.index] ? fetched(x, s.index)
                              : (struct sgx535_vertex_source){s.kind, 0, 0, x->sa[s.index]};
    m.negate = s.negate, m.absolute = s.absolute;
    return m;
}

/* The read of instruction I, whose sources are already mapped, into x->channel[I]. SAMPLE_COMPARE's
 * reference is its third source; the LOD follows the coordinates and the reference. */
static void expand_read(struct expander *x, uint32_t i, const struct sgx535_vertex_instruction *in,
                        uint32_t sampler, const struct sgx535_vertex_sampler *f)
{
    const unsigned dims = f->target == SGX535_VERTEX_TARGET_2D ? 2u : 3u;
    struct sgx535_vertex_source c[3], lod, lambda, ch[4], ref = none;
    const bool compared = in->opcode == SGX535_VERTEX_SAMPLE_COMPARE;
    /* a read of another target than its form's, a compare without a reference, a level choice that
     * cannot be made, an unknown texel class */
    if (f->texel > SGX535_VERTEX_TEXEL_D24S8 ||
        (in->opcode == SGX535_VERTEX_SAMPLE_CUBE) != (dims == 3u) || (compared && dims == 3u) ||
        (f->compare && !compared) || f->levels > 16u || f->mip > 2u ||
        (f->levels && (f->select || f->cube)) ||
        (f->volume && (f->target != SGX535_VERTEX_TARGET_3D || !f->levels)) ||
        (f->cube && f->target != SGX535_VERTEX_TARGET_CUBE)) {
        x->ok = false;
        return;
    }
    lod = in->source[in->opcode == SGX535_VERTEX_SAMPLE ? 2u : 3u];
    for (unsigned k = 0; k < dims; k++)
        c[k] = in->source[k];
    if (f->compare) /* GL's reference, clamped to [0, 1] */
        ref = op3(x, SGX535_VERTEX_MIN,
                  op3(x, SGX535_VERTEX_MAX, in->source[2], literal(x, 0.0f), none),
                  literal(x, 1.0f), none);
    lambda = f->lod || f->levels || f->select || f->cube >= SGX535_FS_PADDED_CHAIN
                 ? lambda_of(x, sampler, lod)
                 : lod;
    if (f->lod) /* the words carry no bias: the unit reads at GL's lambda */
        lod = lambda;
    if (f->lod_cutoff) /* lambda <= 0.5 magnifies: the unit's level 0, magnified, at -1 */
        lod = select_if(x, SGX535_VERTEX_LE,
                        op3(x, SGX535_VERTEX_MAD, lod, literal(x, 2.0f), literal(x, -1.0f)),
                        literal(x, -1.0f), lod);
    if (f->levels) {
        levels_read(x, sampler, f, c, lambda, ref, ch);
    } else if (f->cube) {
        cube_read(x, sampler, f, c, lod, lambda, ch);
    } else if (f->select) {
        const struct level unit = {.words = SGX535_FS_CONSTANT_TEXTURE_DECODE,
                                   .word_base = sampler << 4},
                           level0 = {.words = SGX535_FS_CONSTANT_TEXTURE_LEVEL0,
                                     .word_base = sampler << 4,
                                     .sizes = SGX535_FS_CONSTANT_TEXSIZE,
                                     .size_base = sampler << 2};
        struct sgx535_vertex_source magnified[4];
        filtered(x, sampler, f, &unit, false, c, lod, ref, ch);
        filtered(x, sampler, f, &level0, true, c, literal(x, 0.0f), ref, magnified);
        for (unsigned g = 0; g < 4u; g++)
            ch[g] = select_if(x, SGX535_VERTEX_LE, add(x, lambda, literal(x, -0.5f)), magnified[g],
                              ch[g]);
    } else {
        const struct level texture = {.words = f->decode ? SGX535_FS_CONSTANT_TEXTURE_DECODE
                                                         : SGX535_FS_CONSTANT_TEXTURE,
                                      .word_base = sampler << 4,
                                      .sizes = SGX535_FS_CONSTANT_TEXSIZE,
                                      .size_base = sampler << 2};
        filtered(x, sampler, f, &texture, f->linear, c, lod, ref, ch);
    }
    for (unsigned g = 0; g < 4u; g++)
        x->channel[i][g] = held(x, ch[g]);
}

static bool sample_op(uint8_t opcode)
{
    return opcode == SGX535_VERTEX_SAMPLE || opcode == SGX535_VERTEX_SAMPLE_CUBE ||
           opcode == SGX535_VERTEX_SAMPLE_COMPARE;
}

/* The sampler of a read to expand, or -1 for a read the link makes as it is. */
static int expanded_sampler(const struct expander *x, const struct sgx535_vertex_instruction *in)
{
    const struct sgx535_vertex_nir_program *p = x->in;
    if (!sample_op(in->opcode) || in->target >= p->constant_count ||
        p->constant[in->target].kind != SGX535_VERTEX_TEXTURE)
        return -1;
    const uint32_t sampler = p->constant[in->target].value >> 2;
    return sampler < SGX535_VERTEX_SAMPLERS && x->forms[sampler].expand ? (int)sampler : -1;
}

/* P with its expanded reads and with the constants FETCH read from the draw's copy, into OUT.
 * *FULL: refused for want of SA registers. */
static enum sgx535_vertex_status expand(const struct sgx535_vertex_nir_program *p,
                                        const struct sgx535_vertex_sampler *samplers,
                                        const bool *fetch, bool *full,
                                        struct sgx535_vertex_nir_program *out)
{
    struct expander x = {.in = p, .out = out, .forms = samplers, .ok = true, .fetch = fetch};
    enum sgx535_vertex_status status = SGX535_VERTEX_UNSUPPORTED;
    bool *block = calloc(p->count + 1u, sizeof(*block)); /* one starts here */
    x.map = calloc(p->count + 1u, sizeof(*x.map));
    x.channel = calloc(p->count + 1u, sizeof(*x.channel));
    x.start = calloc(p->count + 1u, sizeof(*x.start));
    if (!block || !x.map || !x.channel || !x.start)
        goto done;
    memcpy(out, p, offsetof(struct sgx535_vertex_nir_program, instruction));
    out->count = out->constant_count = 0;
    for (uint32_t k = 0; k < p->constant_count; k++)
        if (!fetch[k]) {
            x.sa[k] = (uint16_t)out->constant_count;
            out->constant[out->constant_count++] = p->constant[k];
        }
    out->zero = x.sa[p->zero], out->one = x.sa[p->one];
    out->snorm8 = x.sa[p->snorm8], out->snorm16 = x.sa[p->snorm16];
    block[0] = true;
    for (uint32_t i = 0; i < p->count; i++)
        if (p->instruction[i].opcode == SGX535_VERTEX_BR)
            block[i + 1u] = block[p->instruction[i].target] = true;
    for (uint32_t i = 0; i < p->count && x.ok; i++) {
        struct sgx535_vertex_instruction in = p->instruction[i];
        x.start[i] = (uint16_t)out->count;
        for (uint32_t k = 0; block[i] && k < p->constant_count; k++)
            x.lane[k] = NONE;
        const int sampler = expanded_sampler(&x, &in);
        for (unsigned k = 0; k < sgx535_vertex_source_count(in.opcode); k++) {
            const struct sgx535_vertex_source s = in.source[k];
            if (in.opcode == SGX535_VERTEX_CHANNEL && s.kind == SGX535_VERTEX_VALUE &&
                s.index < i && expanded_sampler(&x, &p->instruction[s.index]) >= 0)
                continue; /* the channel of an expanded read, below */
            if (s.kind == SGX535_VERTEX_VALUE && (s.index >= i || x.map[s.index].index == NONE)) {
                x.ok = false;
                break;
            }
            in.source[k] = moved(&x, s);
        }
        if (!x.ok)
            break;
        if (sample_op(in.opcode) && in.target < p->constant_count)
            in.target = x.sa[in.target];
        if (sampler >= 0) {
            x.uniform = in.uniform;
            x.unit = in.target;
            expand_read(&x, i, &in, (uint32_t)sampler, &samplers[sampler]);
            x.map[i] = (struct sgx535_vertex_source){SGX535_VERTEX_VALUE, 0, 0, NONE};
            continue;
        }
        if (in.opcode == SGX535_VERTEX_CHANNEL &&
            p->instruction[i].source[0].kind == SGX535_VERTEX_VALUE &&
            expanded_sampler(&x, &p->instruction[p->instruction[i].source[0].index]) >= 0) {
            const struct sgx535_vertex_source s =
                x.channel[p->instruction[i].source[0].index][in.condition & 3u];
            if (in.output >= 0 || in.reg) {
                x.uniform = in.uniform;
                const struct sgx535_vertex_source m = op1(&x, SGX535_VERTEX_MOV, s);
                if (x.ok) {
                    out->instruction[m.index].output = in.output;
                    out->instruction[m.index].reg = in.reg;
                }
                x.map[i] = m;
            } else
                x.map[i] = s;
            continue;
        }
        if (out->count >= SGX535_VERTEX_MAX_INSTRUCTIONS) {
            x.ok = false;
            break;
        }
        out->instruction[out->count] = in;
        x.map[i] = value(out->count++);
    }
    if (!x.ok)
        goto done;
    x.start[p->count] = (uint16_t)out->count;
    for (uint32_t i = 0; i < out->count; i++)
        if (out->instruction[i].opcode == SGX535_VERTEX_BR)
            out->instruction[i].target = x.start[out->instruction[i].target];
    for (uint32_t o = 0; o <= out->output_count; o++)
        for (unsigned c = 0; c < 4u; c++) {
            struct sgx535_vertex_source *d = o ? &out->output[o - 1u].source[c] : &out->position[c];
            if (o && !((unsigned)out->output[o - 1u].written >> c & 1u))
                continue;
            if (d->kind == SGX535_VERTEX_VALUE &&
                (d->index >= p->count || x.map[d->index].index == NONE))
                goto done;
            *d = moved(&x, *d);
        }
    status = SGX535_VERTEX_OK;
done:
    *full = x.full;
    free(block);
    free(x.map);
    free(x.channel);
    free(x.start);
    return status;
}

/* Adds a vec4 of CB0 to FETCH: the one that frees the most SA registers, then the one read least,
 * a read in a loop as often as the shortest loop left runs. No dword that an output copies, which
 * no instruction reads, nor one that what all of a task's instances compute alike reads: a branch
 * may depend on that, and a fetch skips the invalid instances. False without another. */
static bool fetch_more(const struct sgx535_vertex_nir_program *p,
                       bool fetch[SGX535_VERTEX_CONSTANTS])
{
    uint32_t reads[SGX535_VERTEX_CONSTANTS] = {0}, most = 0, least = 0, best = 0;
    bool kept[SGX535_VERTEX_CONSTANTS] = {false};
    /* backwards: LOOP is the start of the outermost loop open there */
    for (uint32_t i = p->count, loop = UINT32_MAX; i-- > 0;) {
        const struct sgx535_vertex_instruction *in = &p->instruction[i];
        if (in->opcode == SGX535_VERTEX_BR && in->target <= i && in->target < loop)
            loop = in->target;
        for (unsigned k = 0; k < sgx535_vertex_source_count(in->opcode); k++)
            if (in->source[k].kind == SGX535_VERTEX_CONSTANT) {
                reads[in->source[k].index] += loop <= i ? 4u : 1u;
                kept[in->source[k].index] |= in->uniform;
            }
    }
    for (unsigned c = 0; c < 4u; c++) {
        if (p->position[c].kind == SGX535_VERTEX_CONSTANT)
            kept[p->position[c].index] = true;
        for (uint32_t o = 0; o < p->output_count; o++)
            if ((unsigned)p->output[o].written >> c & 1u &&
                p->output[o].source[c].kind == SGX535_VERTEX_CONSTANT)
                kept[p->output[o].source[c].index] = true;
    }
    for (uint32_t k = 0; k < p->constant_count; k++)
        kept[k] |= fetch[k] || p->constant[k].kind != SGX535_VERTEX_WORD ||
                   (p->constant[k].value & ~3u) + p->memory_words > UINT16_MAX;
    for (uint32_t k = 0; k < p->constant_count; k++) {
        uint32_t frees = 0, read = 0;
        for (uint32_t j = 0; !kept[k] && j < p->constant_count; j++)
            if (!kept[j] && p->constant[j].value / 4u == p->constant[k].value / 4u)
                frees++, read += reads[j];
        if (frees > most || (frees && frees == most && read < least))
            most = frees, least = read, best = p->constant[k].value / 4u;
    }
    for (uint32_t k = 0; k < p->constant_count; k++)
        fetch[k] |= !kept[k] && p->constant[k].value / 4u == best;
    return most != 0;
}

enum sgx535_vertex_status
sgx535_vertex_nir_texture(const struct sgx535_vertex_nir_program *p,
                          const struct sgx535_vertex_sampler samplers[SGX535_VERTEX_SAMPLERS],
                          struct sgx535_vertex_nir_program *out)
{
    static const bool none_fetched[SGX535_VERTEX_CONSTANTS];
    if (!p || !samplers || !out || out == p || p->count > SGX535_VERTEX_MAX_INSTRUCTIONS)
        return SGX535_VERTEX_INVALID;
    bool full;
    return expand(p, samplers, none_fetched, &full, out);
}

enum sgx535_vertex_status
sgx535_vertex_nir_texture_spill(const struct sgx535_vertex_nir_program *p,
                                const struct sgx535_vertex_sampler samplers[SGX535_VERTEX_SAMPLERS],
                                struct sgx535_vertex_nir_program *out)
{
    bool fetch[SGX535_VERTEX_CONSTANTS] = {false}, full;
    if (expand(p, samplers, fetch, &full, out) == SGX535_VERTEX_OK)
        return SGX535_VERTEX_UNSUPPORTED;
    enum sgx535_vertex_status status = SGX535_VERTEX_UNSUPPORTED;
    while (full && fetch_more(p, fetch))
        status = expand(p, samplers, fetch, &full, out);
    return status;
}

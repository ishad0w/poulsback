// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The fragment backend (src/compiler/fs_emit.c, fs_flow.c, fs_epilogue.c) on the host:
 * IR programs, hand-written and random, are compiled and linked; the words run
 * on the USSE model (sgx535_use_sim.c) and must give the bytes an IR
 * interpreter here gives, pixel for pixel of a quad; the epilogue variants
 * against GL's blend, mask, logic-op and alpha rules. --dump prints every
 * linked word with the model's text, --part K/N runs one of N parts of the
 * suite.
 * CPU only: no claim about the hardware's arithmetic. */
#include "poulsback_selfcheck.h"
#include "sgx535_loop_budget.h"
#include "sgx535_fs.h"
#include "sgx535_render.h"
#include "va_bob.h"
#include "sgx535_secondary_upload_internal.h"
#include "sgx535_use_sim.c" /* the model, compiled with the test */
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned checks, failures, programs, words_total;
static bool dump;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                           \
        }                                                                                          \
    } while (0)

static int rnd(unsigned *s)
{
    *s = *s * 1103515245u + 12345u;
    return (int)(*s >> 16 & 0x7fffu);
}

/* The unit samples in the quad's invalid pixels too, so the three words that name a read's texture
 * have to be one texture's there as well. A temporary among them is only ever moved to: by moves
 * without .skipinv, the first of them in every pixel, and the later ones of the three words under
 * the same predicates, whatever those are in an invalid pixel. No word made on one side of a place
 * that a branch goes to is read on the other: behind an if it could be the other arm's. MOVES
 * numbers a register's moves since that first one, 0 for a register without a valid word. */
static bool use_branch(const uint32_t *pair)
{
    return (pair[1] >> 27) == 31 && (pair[1] >> 20 & 3u) == 0 && (pair[1] >> 6 & 7u) == 1;
}
static bool sample_state_valid(const struct sgx535_fs_program *p)
{
    static bool target[SGX535_FS_MAX_WORDS / 2u + 1u];
    uint32_t moves[128] = {0}, tests = 0;
    memset(target, 0, sizeof(target));
    for (uint32_t k = 0; k < p->instruction_count; k++) {
        const uint32_t to = k + (((p->words[2u * k] & 0xfffu) ^ 0x800u) - 0x800u);
        if (use_branch(&p->words[2u * k]) && to <= p->instruction_count)
            target[to] = true;
    }
    for (uint32_t k = 0; k < p->instruction_count; k++) {
        if (target[k])
            memset(moves, 0, sizeof(moves));
        const uint32_t w0 = p->words[2u * k], w1 = p->words[2u * k + 1u];
        const uint32_t family = w1 >> 27, predicate = w1 >> 24 & 7u;
        const struct operand from = src1(w0, w1), to = dst(w0, w1, true);
        if (family == 28)
            for (unsigned w = 0; from.kind == K_R && w < 3; w++)
                if (!moves[from.number + w] || moves[from.number + w] != moves[from.number])
                    return false;
        tests += family == 9;
        if (to.kind != K_R || family == 9 || family == 28 || family > 29)
            continue;
        if (family != 5 || w1 >> 8 & 7u || w1 & SKIPINV ||
            (from.kind == K_R && !moves[from.number]))
            moves[to.number] = 0;
        else if (!predicate)
            moves[to.number] = from.kind == K_R ? moves[from.number] : 1;
        else if (moves[to.number])
            moves[to.number] = moves[to.number] * 31u + tests * 8u + predicate;
    }
    return true;
}
static bool tests_p0(const uint32_t w[2])
{
    return w[1] >> 27 == 9 && !(w[1] >> 2 & 3u);
}
/* With per-pixel flow no word reads p0 behind a branch before the next TEST into it: whether an
 * instance keeps it there is not known (fs_flow.c). */
static bool predicates_beside_branches(const struct sgx535_fs_program *p)
{
    bool lost = false;
    for (uint32_t k = 0; p->per_instance && k < p->instruction_count; k++) {
        const uint32_t *w = &p->words[2u * k];
        char text[160];
        if (!sgx535_sim_text(w[0], w[1], text, sizeof(text)))
            return false;
        if (lost && (!strncmp(text, "p0 ", 3) || !strncmp(text, "!p0 ", 4)))
            return false;
        lost = (lost || use_branch(w)) && !tests_p0(w);
    }
    return true;
}
/* Every program this file compiles is held to both. */
static enum sgx535_fs_status compile_checked(const struct sgx535_fs_instruction *ir, uint32_t count,
                                             const struct sgx535_fs_key *key,
                                             struct sgx535_fs_program *out)
{
    const enum sgx535_fs_status status = sgx535_fs_compile(ir, count, key, out);
    CHECK(status != SGX535_FS_OK || (sample_state_valid(out) && predicates_beside_branches(out)));
    return status;
}
#define sgx535_fs_compile compile_checked

/* ---- a deterministic texture -------------------------------------------------- */
/* The variant's samplers (formats) that the model's reads and the interpreter
 * share. */
static const struct sgx535_fs_key *texture_key;
static int endpoint_depth = -1;
static bool render_sampling; /* Only the Render oracle models descriptor edge clamping. */

/* The volume fixtures' image: a volume read of an active fixture takes the nearest texel of
 * an S x S x DEPTH image, clamped to its edges (the texture unit's hardware axes) and the
 * texel's centre as the coordinate, so a tap past [0, 1] reads the edge texel in the
 * interpreter, the model and the oracle alike. PIGLIT: texwrap's 8-texel image and border colour. */
static bool padded_volume_fixture, padded_volume_oracle, padded_linear;
static unsigned padded_n[3] = {9, 7, 3}, padded_p[3] = {16, 8, 4};
/* An apron read's texture size (SGX535_FS_CONSTANT_APRON): its copy is two texels larger
 * (apron 1), or none (apron 2). */
static unsigned apron_n[2] = {3, 5};
/* The map of AXIS for sampler S: its scale, or its bias. */
static float apron_part(const struct sgx535_fs_sampler *s, unsigned axis, bool bias)
{
    const unsigned size = apron_n[axis];
    const float n = (float)size, p = s->apron == SGX535_FS_APRON_COPY ? n + 2.0f : n,
                shift = s->wrap[axis]        ? 1.0f / 128.0f
                        : size & (size - 1u) ? (float)sgx535_fs_npot_bias_steps(size) / 1024.0f
                                             : 0.0f;
    return bias ? ((p - n) * 0.5f + shift) / p : n / p;
}
static struct {
    bool active, piglit;
    unsigned size, depth;
} volume_fixture;

/* The extent of axis K of a texture the TEXSIZE constants describe: 64, or a volume fixture's. */
static float volume_extent(unsigned k)
{
    return padded_linear           ? (float)padded_n[k]
           : volume_fixture.active ? (float)(k == 2 ? volume_fixture.depth : volume_fixture.size)
                                   : 64.0f;
}

/* texwrap's texel (X, Y) of a plane for GL_RGBA8: red, cyan, blue and orange corners, a
 * checker of white and black between. */
static void texwrap_texel(unsigned x, unsigned y, float rgba[4])
{
    static const float corner[4][4] = {
        {1, 0, 0, 0.8f}, {0, 1, 1, 0.6f}, {0, 0, 1, 0.4f}, {1, 0.6f, 0.3f, 0.2f}};
    static const float white[4] = {1, 1, 1, 1}, black[4] = {0, 0, 0, 0};
    const unsigned last = volume_fixture.size - 1u;
    memcpy(rgba,
           (x == 0 || x == last) && (y == 0 || y == last)
               ? corner[(y == last ? 2u : 0u) + (x == last ? 1u : 0u)]
           : (x + y) & 1u ? white
                          : black,
           4 * sizeof(float));
}

/* GL's R, G, B, A of SAMPLER at C, in [0, 1]. */
static void content(unsigned sampler, const float c[3], unsigned dim, float rgba[4])
{
    float u = c[0], v = dim > 1 ? c[1] : 0.0f, w = dim > 2 ? c[2] : 0.0f;
    if (render_sampling) {
        u = fminf(1.0f, fmaxf(0.0f, u));
        v = fminf(1.0f, fmaxf(0.0f, v));
        w = fminf(1.0f, fmaxf(0.0f, w));
    }
    if (padded_volume_fixture && dim == 3) {
        float *axis[3] = {&u, &v, &w};
        for (unsigned k = 0; k < 3; k++) {
            const unsigned i = (unsigned)floorf(*axis[k] * (float)padded_p[k]);
            CHECK(i < padded_n[k]);
            *axis[k] = ((float)i + 0.5f) / (float)padded_n[k];
        }
    }
    if (volume_fixture.active && dim == 3) {
        float *axis[3] = {&u, &v, &w};
        unsigned index[3];
        for (unsigned k = 0; k < 3; k++) {
            const float n = volume_extent(k),
                        i = fminf(fmaxf(floorf(*axis[k] * n), 0.0f), n - 1.0f);
            index[k] = (unsigned)i;
            *axis[k] = (i + 0.5f) / n;
        }
        if (volume_fixture.piglit) {
            texwrap_texel(index[0], index[1], rgba);
            return;
        }
    }
    /* a volume fixture's R and G change with the slice too: every result class shows one */
    const float slice =
        (volume_fixture.active || padded_volume_fixture || padded_volume_oracle) && dim == 3 ? w
                                                                                             : 0.0f;
    rgba[0] = u * 3.7f + (float)sampler * 0.13f + slice * 1.3f -
              floorf(u * 3.7f + (float)sampler * 0.13f + slice * 1.3f);
    rgba[1] = v * 2.3f + slice * 0.7f - floorf(v * 2.3f + slice * 0.7f);
    rgba[2] = (u + v + w) * 1.9f - floorf((u + v + w) * 1.9f);
    rgba[3] = (float)(64u + sampler * 7u) / 255.0f;
    if (endpoint_depth >= 0 && sampler == 2)
        rgba[0] = (float)endpoint_depth;
}

/* An F32 below 65520 as IEEE half bits, round to nearest even. */
static uint32_t half_bits(float f)
{
    uint32_t x;
    int e;
    float m;
    if (fabsf(f) < 0x1p-14f) /* no implicit one; 1024 is the smallest number with one */
        return (f < 0 ? 0x8000u : 0u) | (uint32_t)lrintf(ldexpf(fabsf(f), 24));
    m = frexpf(fabsf(f), &e);          /* f = m 2^e, m in [0.5, 1) */
    x = (uint32_t)lrintf(m * 2048.0f); /* 11 bits with the implicit one */
    if (x == 2048u)
        x = 1024u, e++;
    return (f < 0 ? 0x8000u : 0u) | (uint32_t)(e + 14) << 10 | (x & 1023u);
}
static float half_value(uint32_t h)
{
    const int e = (int)(h >> 10 & 31u);
    return ldexpf((float)((h & 1023u) | (e ? 1024u : 0u)), e ? e - 25 : -24) *
           (h & 0x8000u ? -1.0f : 1.0f);
}

/* A D24S8 word's 24-bit depth at C (GL's R in [0, 1]). */
static uint32_t depth_word(float r)
{
    return (uint32_t)lrint(16777215.0 * (double)r);
}
/* Its depth as the backend rebuilds it: each byte unpacked to b / 255, then
 * multiply-adds by 255 times its weight over 2^24 - 1, low byte first. */
static float depth_value(uint32_t d)
{
    static const uint32_t weight[3] = {0x377f0001u, 0x3b7f0001u, 0x3f7f0001u};
    float w[3], a = 0.0f;
    memcpy(w, weight, sizeof(w));
    for (unsigned k = 0; k < 3; k++)
        a = (float)(d >> (8u * k) & 0xffu) / 255.0f * w[k] + a;
    return a;
}

/* An Xv frame (VIDEO_W x VIDEO_H luma) in the two forms a client sends: three planes, the
 * chroma halved in both directions (nearest replicates it), or one half-width texture of
 * Y0 U Y1 V (YUY2) or U Y0 V Y1 (UYVY) groups. The planar chroma plane row j is the image's
 * chroma row 2j. */
#define VIDEO_W 48u
#define VIDEO_H 16u
struct video_image {
    bool planar, uyvy, nv12; /* NV12: planar, its chroma one U88 plane (U byte 0, V byte 1) */
    uint8_t y[VIDEO_H][VIDEO_W], cb[VIDEO_H][VIDEO_W / 2], cr[VIDEO_H][VIDEO_W / 2];
};
static const struct video_image *video_sampling; /* set: texel() serves this frame */

/* The extent of SAMPLER's texture, the TEXSIZE constant for component COMP (0 width, 1 height). */
static float video_extent(const struct video_image *image, unsigned sampler, unsigned comp)
{
    const bool chroma = image->planar && sampler;
    const unsigned size[2] = {VIDEO_W >> (chroma || !image->planar ? 1u : 0u),
                              VIDEO_H >> (chroma ? 1u : 0u)};
    return comp < 2 ? (float)size[comp] : 1.0f;
}

/* What the nearest, clamp-to-edge read of IMAGE returns at C: one replicated byte for a plane,
 * the memory order's dword for the packed texture. */
static uint32_t video_texel(const struct video_image *image, unsigned sampler, const float c[3])
{
    const unsigned w = (unsigned)video_extent(image, sampler, 0),
                   h = (unsigned)video_extent(image, sampler, 1);
    const unsigned x = (unsigned)fminf(fmaxf(floorf(c[0] * (float)w), 0.0f), (float)(w - 1u)),
                   row = (unsigned)fminf(fmaxf(floorf(c[1] * (float)h), 0.0f), (float)(h - 1u));
    if (image->nv12 && sampler == 1)
        return image->cb[2u * row][x] | (uint32_t)image->cr[2u * row][x] << 8;
    if (image->planar)
        return (sampler == 0   ? image->y[row][x]
                : sampler == 1 ? image->cb[2u * row][x]
                               : image->cr[2u * row][x]) *
               0x01010101u;
    const uint32_t y0 = image->y[row][2u * x], y1 = image->y[row][2u * x + 1u],
                   cb = image->cb[row][x], cr = image->cr[row][x];
    return image->uyvy ? cb | y0 << 8 | cr << 16 | y1 << 24 : y0 | cb << 8 | y1 << 16 | cr << 24;
}

/* The class of the words that a read of S takes from the unit: an sRGB view decoded in USE reads
 * its storage. */
static uint8_t unit_result(const struct sgx535_fs_sampler *s)
{
    const bool stored =
        s->decode == SGX535_FS_DECODE_ALWAYS || s->decode == SGX535_FS_DECODE_DEPENDENT;
    return stored ? s->storage : s->result;
}
static float srgb_linear(unsigned byte)
{
    const double x = byte / 255.0;
    return (float)(x < 0.04045 ? x / 12.92 : pow((x + 0.055) / 1.055, 2.4));
}

/* The dword the texture unit returns for plane PLANE of SAMPLER's format. */
static uint32_t texel(void *data, unsigned sampler, unsigned plane, const float c[3], unsigned dim)
{
    const uint8_t result = texture_key ? unit_result(&texture_key->sampler[sampler]) : 0;
    float x[4];
    uint32_t b[4];
    (void)data;
    if (video_sampling)
        return video_texel(video_sampling, sampler, c);
    if (texture_key && dim == 3)
        for (unsigned k = 0; k < dim; ++k)
            if (texture_key->sampler[sampler].wrap[k] == SGX535_FS_WRAP_BORDER ||
                (texture_key->sampler[sampler].linear &&
                 texture_key->sampler[sampler].wrap[k] == SGX535_FS_WRAP_CLAMP))
                CHECK(c[k] >= 0.0f && c[k] <= 1.0f);
    content(sampler, c, dim, x);
    for (unsigned k = 0; k < 4; k++)
        b[k] = (uint32_t)lrintf(255.0f * x[k]);
    switch (result) {
    case SGX535_FS_RESULT_U8:
        return b[0] * 0x01010101u; /* CHANREPLICATE */
    case SGX535_FS_RESULT_U88:
        return b[0] | b[1] << 8;
    case SGX535_FS_RESULT_U16:
        return (uint32_t)lrintf(65535.0f * x[0]);
    case SGX535_FS_RESULT_F32:
        return sgx535_sim_bits(x[0]);
    case SGX535_FS_RESULT_F16X4:
        return half_bits(x[2 * plane]) | half_bits(x[2 * plane + 1]) << 16;
    case SGX535_FS_RESULT_F32X4:
        return sgx535_sim_bits(x[plane]);
    case SGX535_FS_RESULT_D24S8:
        return depth_word(x[0]) | b[3] << 24; /* a depth plane's word, stencil above */
    case SGX535_FS_RESULT_U16X4:              /* B G, then R A */
        return (uint32_t)lrintf(65535.0f * x[plane ? 0 : 2]) |
               (uint32_t)lrintf(65535.0f * x[plane ? 3 : 1]) << 16;
    default:
        return b[2] | b[1] << 8 | b[0] << 16 | b[3] << 24; /* B8G8R8A8: R in byte 2 */
    }
}

/* GL's value of a read's channels (0-3), as the format stores them: the
 * channels it lacks are 0 (G, B) and 1 (A). */
static void stored(unsigned sampler, const float c[3], unsigned dim, float ch[4])
{
    uint8_t result = texture_key->sampler[sampler].result;
    float x[4];
    content(sampler, c, dim, x);
    for (unsigned k = 0; k < 4; k++) {
        float byte = (float)lrintf(255.0f * x[k]) / 255.0f;
        unsigned have = result == SGX535_FS_RESULT_U8X4 || result == SGX535_FS_RESULT_F16X4 ||
                                result == SGX535_FS_RESULT_F32X4 || result == SGX535_FS_RESULT_U16X4
                            ? 4u
                        : result == SGX535_FS_RESULT_U88 ? 2u
                                                         : 1u;
        ch[k] = k >= have                          ? (k == 3 ? 1.0f : 0.0f)
                : result == SGX535_FS_RESULT_D24S8 ? depth_value(depth_word(x[k]))
                : unit_result(&texture_key->sampler[sampler]) != result
                    ? (k < 3 ? srgb_linear((unsigned)lrintf(255.0f * x[k])) : byte)
                : result == SGX535_FS_RESULT_U16 || result == SGX535_FS_RESULT_U16X4
                    ? (float)lrintf(65535.0f * x[k]) / 65535.0f
                : result == SGX535_FS_RESULT_F32   ? x[k]
                : result == SGX535_FS_RESULT_F32X4 ? x[k]
                : result == SGX535_FS_RESULT_F16X4 ? half_value(half_bits(x[k]))
                                                   : byte;
    }
}

static float wrapped(float c, uint8_t mode)
{
    float f = c - floorf(c), m;
    if (mode == SGX535_FS_WRAP_REPEAT)
        return f;
    m = 2.0f * (c * 0.5f - floorf(c * 0.5f)) - 1.0f;
    return mode == SGX535_FS_WRAP_MIRRORED ? 1.0f - fabsf(m) : c;
}

/* A bilinear read in USE of a 64 x 64 texture (the TEXSIZE constants): the
 * four texel centres around (u 64 - 1/2, v 64 - 1/2), each wrapped, every
 * channel weighted by the fractions, in the backend's order. A border or
 * GL_CLAMP axis (its u clamped to [0, 1] first) weights each tap by whether
 * it lies inside [0, 1]; WEIGHT is the inside taps' weight and the outside
 * ones'. A shadow read (GL 2.1 3.8.14) weights each tap's pass of REF instead of its depth,
 * the outside share the border depth's pass (the border component the swizzle reads depth
 * from), and leaves the inside weight 1 and the outside one 0 for texc. */
static float border_value(unsigned sampler, unsigned comp);
static float border_depth(unsigned sampler);
static float shadow_test(unsigned func, float ref, float depth);
static void bilinear(unsigned sampler, const float c[3], float ref, float out[4], float weight[2])
{
    const struct sgx535_fs_sampler *s = &texture_key->sampler[sampler];
    const uint8_t *wrap = texture_key->sampler[sampler].wrap;
    float x[2], f[2], t[4][4], in[4], r0, r1;
    for (unsigned k = 0; k < 2; k++) {
        float u = wrap[k] == SGX535_FS_WRAP_CLAMP ? fminf(fmaxf(c[k], 0.0f), 1.0f) : c[k];
        x[k] = u * 64.0f + -0.5f;
        f[k] = x[k] - floorf(x[k]);
        x[k] = f[k] * -1.0f + x[k];
    }
    for (unsigned q = 0; q < 4; q++) {
        float at[3] = {0, 0, 0};
        in[q] = 1.0f;
        for (unsigned k = 0; k < 2; k++) {
            at[k] = (x[k] + ((k ? q / 2u : q % 2u) ? 1.5f : 0.5f)) * 0.015625f;
            if (wrap[k] == SGX535_FS_WRAP_BORDER || wrap[k] == SGX535_FS_WRAP_CLAMP)
                in[q] = fabsf(at[k] - 0.5f) > 0.5f ? 0.0f : in[q];
            else if (wrap[k])
                at[k] = wrapped(at[k], wrap[k]);
        }
        stored(sampler, at, 2, t[q]);
        if (s->compare)
            t[q][0] = shadow_test(s->compare - 1u, ref, t[q][0]);
        for (unsigned k = 0; k < 4; k++)
            t[q][k] *= in[q];
    }
    for (unsigned k = 0; k < 4; k++) {
        r0 = (t[1][k] - t[0][k]) * f[0] + t[0][k], r1 = (t[3][k] - t[2][k]) * f[0] + t[2][k];
        out[k] = (r1 - r0) * f[1] + r0;
    }
    r0 = (in[1] - in[0]) * f[0] + in[0], r1 = (in[3] - in[2]) * f[0] + in[2];
    weight[0] = (r1 - r0) * f[1] + r0;
    weight[1] = weight[0] * -1.0f + 1.0f;
    if (s->compare) {
        out[0] += weight[1] * shadow_test(s->compare - 1u, ref, border_depth(sampler));
        weight[0] = 1.0f, weight[1] = 0.0f;
    }
}

/* A trilinear read in USE of an S x S x DEPTH volume (volume_extent), in the backend's order:
 * bilinear()'s four taps on the slices z0 = floor(r d - 1/2) and z0 + 1, each tap read at its
 * R centre, weighted as 2D, the slices' channels and inside weights lerped by the fraction of
 * r d - 1/2. A bordered R (a linear read's BORDER or CLAMP) flags its slice outside [0, 1] and
 * clamps its centre; every bordered axis of a tap clamps after its flag. */
static void trilinear(unsigned sampler, const float c[3], float out[4], float weight[2])
{
    const uint8_t *wrap = texture_key->sampler[sampler].wrap;
    float x[3], f[3], slice[2][4], slice_in[2];
    for (unsigned k = 0; k < 3; k++) {
        const float u = wrap[k] == SGX535_FS_WRAP_CLAMP ? fminf(fmaxf(c[k], 0.0f), 1.0f) : c[k];
        x[k] = u * volume_extent(k) + -0.5f;
        f[k] = x[k] - floorf(x[k]);
        x[k] = f[k] * -1.0f + x[k];
    }
    for (unsigned j = 0; j < 2; j++) {
        float rc = (x[2] + (j ? 1.5f : 0.5f)) * (1.0f / volume_extent(2)), r_in = 1.0f, t[4][4],
              in[4], r0, r1;
        if (wrap[2] >= SGX535_FS_WRAP_BORDER) {
            r_in = fabsf(rc - 0.5f) > 0.5f ? 0.0f : 1.0f;
            rc = fminf(fmaxf(rc, 0.0f), 1.0f);
        }
        for (unsigned q = 0; q < 4; q++) {
            float at[3] = {0, 0, rc};
            in[q] = r_in;
            for (unsigned k = 0; k < 2; k++) {
                at[k] = (x[k] + ((k ? q / 2u : q % 2u) ? 1.5f : 0.5f)) * (1.0f / volume_extent(k));
                if (wrap[k] >= SGX535_FS_WRAP_BORDER) {
                    in[q] = fabsf(at[k] - 0.5f) > 0.5f ? 0.0f : in[q];
                    at[k] = fminf(fmaxf(at[k], 0.0f), 1.0f);
                } else if (wrap[k])
                    at[k] = wrapped(at[k], wrap[k]);
            }
            stored(sampler, at, 3, t[q]);
            for (unsigned k = 0; k < 4; k++)
                t[q][k] *= in[q];
        }
        for (unsigned k = 0; k < 4; k++) {
            r0 = (t[1][k] - t[0][k]) * f[0] + t[0][k], r1 = (t[3][k] - t[2][k]) * f[0] + t[2][k];
            slice[j][k] = (r1 - r0) * f[1] + r0;
        }
        r0 = (in[1] - in[0]) * f[0] + in[0], r1 = (in[3] - in[2]) * f[0] + in[2];
        slice_in[j] = (r1 - r0) * f[1] + r0;
    }
    for (unsigned k = 0; k < 4; k++)
        out[k] = (slice[1][k] - slice[0][k]) * f[2] + slice[0][k];
    weight[0] = (slice_in[1] - slice_in[0]) * f[2] + slice_in[0];
    weight[1] = weight[0] * -1.0f + 1.0f;
}

/* A sampler's border colour component (the BORDER constants). */
static float border_value(unsigned sampler, unsigned comp)
{
    static const float texwrap[4] = {0.1f, 0.9f, 0.5f, 0.8f};
    if (volume_fixture.active && volume_fixture.piglit)
        return texwrap[comp];
    return 0.125f * (float)(comp + 1u) + 0.0625f * (float)(sampler & 3u);
}

/* The border component the swizzle reads depth from. */
static float border_depth(unsigned sampler)
{
    const uint8_t *swizzle = texture_key->sampler[sampler].swizzle;
    unsigned depth = 0;
    while (depth < 3 && swizzle[depth] != SGX535_FS_SWIZZLE_R &&
           (depth || swizzle[depth] != SGX535_FS_SWIZZLE_SAME))
        depth++;
    return border_value(sampler, depth);
}

/* GL 2.1 table 3.27: 1.0 where REF FUNC DEPTH. */
static float shadow_test(unsigned func, float ref, float depth)
{
    /* ARB_shadow compares the normalized reference, not an unbounded R. */
    if (ref < 0.0f)
        ref = 0.0f;
    else if (ref > 1.0f)
        ref = 1.0f;
    bool r[8] = {false, ref<depth, ref == depth, ref <= depth, ref> depth, ref != depth,
                 ref >= depth, true};
    return r[func & 7u] ? 1.0f : 0.0f;
}

/* The LOD constants of a 2D read of one level under two filters, and GL's filter of it at LOD
 * (before the sampler's bias, whose sum with BIAS keeps to the limit, and the clamps). */
static float mixed_lod[4];
static bool mixed_linear(const struct sgx535_fs_sampler *s, float lod, float bias)
{
    lod += fminf(fmaxf(mixed_lod[0] + bias, -mixed_lod[3]), mixed_lod[3]);
    lod = fminf(fmaxf(lod, mixed_lod[1]), mixed_lod[2]);
    return lod <= (s->depth_mag_linear && !s->depth_min_linear && s->depth_mip ? 0.5f : 0.0f)
               ? s->depth_mag_linear
               : s->depth_min_linear;
}
/* Its nearest texel of the 64 x 64 texture, read at the centre: the border's where a BORDER axis is
 * outside; GL_CLAMP ends at the edge. The value is all inside. */
static void mixed_nearest(unsigned sampler, const float c[3], float ref, float out[4],
                          float weight[2])
{
    const struct sgx535_fs_sampler *s = &texture_key->sampler[sampler];
    float at[3] = {0, 0, 0};
    bool border = false;
    for (unsigned k = 0; k < 2; k++) {
        float i = floorf(c[k] * 64.0f);
        border |= s->wrap[k] == SGX535_FS_WRAP_BORDER && (i < 0.0f || i > 63.0f);
        if (s->wrap[k] == SGX535_FS_WRAP_CLAMP)
            i = fminf(fmaxf(i, 0.0f), 63.0f);
        at[k] = (i + 0.5f) / 64.0f;
        if (s->wrap[k] == SGX535_FS_WRAP_REPEAT || s->wrap[k] == SGX535_FS_WRAP_MIRRORED)
            at[k] = wrapped(at[k], s->wrap[k]);
    }
    stored(sampler, at, 2, out);
    if (s->compare)
        out[0] = shadow_test(s->compare - 1u, ref, border ? border_depth(sampler) : out[0]);
    weight[0] = border && !s->compare ? 0.0f : 1.0f, weight[1] = 1.0f - weight[0];
    for (unsigned k = 0; k < 4 && border && !s->compare; k++)
        out[k] = 0.0f;
}

/* ---- the IR interpreter ---------------------------------------------------------- */
/* The local area (SGX535_FS_LOCAL_*) the model addresses: 128 instances of up to 128 bytes, at an
 * address the draw would give; run() numbers a quad's instances and its pipe from the round. */
#define LOCAL_VA UINT32_C(0x30000000)
#define LOCAL_WORDS 4096u
static uint32_t local_mem[LOCAL_WORDS], local_instance[4], local_pipe;

struct inputs {
    float varying[4][SGX535_FS_MAX_VARYINGS][4]; /* per pixel */
    uint32_t uniform[64];
    float frag[4][4]; /* window x, y, z, w per pixel */
    float height, ysign;
    float origin; /* the target's column 0 in the window (a wide window's stage) */
    unsigned back[4];
    unsigned facing_sense;
};

static float f32(uint32_t bits)
{
    return sgx535_sim_f32(bits);
}
static float modded(float x, uint8_t mod)
{
    if (mod & SGX535_USE_ABS)
        x = fabsf(x);
    if (mod & SGX535_USE_NEG)
        x = -x;
    return x;
}

/* Bytes B, G, R, A of COLOR0 per pixel, as the opaque epilogue packs them. */
static bool interpret(const struct sgx535_fs_instruction *ir, uint32_t n, const struct inputs *in,
                      uint32_t out[4], bool killed[4])
{
    static float v[SGX535_FS_MAX_INSTRUCTIONS][4];
    static float tex[SGX535_FS_MAX_INSTRUCTIONS][4][4];
    static bool outside[SGX535_FS_MAX_INSTRUCTIONS][4];    /* a bordered read's */
    static float weight[SGX535_FS_MAX_INSTRUCTIONS][4][2]; /* a bilinear one's, inside and out */
    float var[SGX535_FS_MAX_VARS][4] = {{0}}, color[4][4] = {{0}};
    uint32_t stack[SGX535_FS_MAX_DEPTH], depth = 0, steps = 0, area[4][256] = {{0}};
    for (uint32_t i = 0; i < n; i++, steps++) {
        const struct sgx535_fs_instruction *x = &ir[i];
        if (steps > 200000)
            return false;
        for (unsigned p = 0; p < 4; p++) {
            float a = 0, b = 0, c = 0;
            if (x->op >= SGX535_FS_MOV && x->op <= SGX535_FS_SEL) {
                a = modded(v[x->src[0]][p], x->mod[0]);
                b = modded(v[x->src[1]][p], x->mod[1]);
                c = modded(v[x->src[2]][p], x->mod[2]);
            }
            switch (x->op) {
            case SGX535_FS_CONST:
                v[i][p] = f32(x->imm);
                break;
            case SGX535_FS_INPUT:
                v[i][p] = in->varying[p][x->index][x->comp];
                break;
            case SGX535_FS_UNIFORM:
                v[i][p] = x->comp == 2   ? (in->uniform[x->index] ? 1.0f : 0.0f)
                          : x->comp == 1 ? (float)(int32_t)in->uniform[x->index]
                                         : f32(in->uniform[x->index]);
                break;
            case SGX535_FS_SYSTEM:
                if (x->index == SGX535_FS_FRAG_Y)
                    v[i][p] = in->ysign * in->frag[p][1] + in->height;
                else if (x->index == SGX535_FS_FRAG_X)
                    v[i][p] = in->frag[p][0] + in->origin;
                else if (x->index == SGX535_FS_FRONT_FACING)
                    v[i][p] = ((in->back[p] ^ in->facing_sense) & 1u) ? 0.0f : 1.0f;
                else
                    v[i][p] = in->frag[p][x->index];
                break;
            case SGX535_FS_MOV:
                v[i][p] = a;
                break;
            case SGX535_FS_ADD:
                v[i][p] = sgx535_sim_multiply_add(a, 1.0f, b);
                break;
            case SGX535_FS_MUL:
                v[i][p] = sgx535_sim_multiply_add(a, b, 0.0f);
                break;
            case SGX535_FS_MAD:
                v[i][p] = sgx535_sim_multiply_add(a, b, c);
                break;
            case SGX535_FS_MIN:
                v[i][p] = fminf(a, b);
                break;
            case SGX535_FS_MAX:
                v[i][p] = fmaxf(a, b);
                break;
            case SGX535_FS_RCP:
                v[i][p] = 1.0f / a;
                break;
            case SGX535_FS_RSQ:
                v[i][p] = 1.0f / sqrtf(a);
                break;
            case SGX535_FS_LOG2:
                v[i][p] = log2f(a);
                break;
            case SGX535_FS_EXP2:
                v[i][p] = exp2f(a);
                break;
            case SGX535_FS_FRACT:
                v[i][p] = (x->imm ? -0.0f : a) - floorf(a);
                break;
            /* coarse: one gradient per quad, from the top-left pixel */
            case SGX535_FS_DDX:
                v[i][p] = modded(v[x->src[0]][1], x->mod[0]) - modded(v[x->src[0]][0], x->mod[0]);
                break;
            case SGX535_FS_DDY:
                v[i][p] = modded(v[x->src[0]][2], x->mod[0]) - modded(v[x->src[0]][0], x->mod[0]);
                break;
            case SGX535_FS_SLT:
                v[i][p] = a < b ? 1.0f : 0.0f;
                break;
            case SGX535_FS_SGE:
                v[i][p] = a >= b ? 1.0f : 0.0f;
                break;
            case SGX535_FS_SEQ:
                v[i][p] = a == b ? 1.0f : 0.0f;
                break;
            case SGX535_FS_SNE:
                v[i][p] = a != b ? 1.0f : 0.0f;
                break;
            case SGX535_FS_SEL:
                v[i][p] = a != 0.0f ? b : c;
                break;
            case SGX535_FS_TEX: {
                const struct sgx535_fs_sampler *s = &texture_key->sampler[x->index];
                float coord[3] = {0, 0, 0};
                unsigned r = x->dim + (x->comp != SGX535_FS_TEX_IMPLICIT ? 1u : 0u);
                outside[i][p] = false;
                for (unsigned k = 0; k < x->dim; k++) {
                    coord[k] = modded(v[x->src[k]][p], x->mod[k]);
                    if (s->wrap[k] == SGX535_FS_WRAP_BORDER && !s->linear) {
                        /* Independent nearest reference: pinned softpipe
                         * indexes floor(c * size), including exactly c==1. */
                        const float index = floorf(coord[k] * volume_extent(k));
                        outside[i][p] |= index < 0.0f || index >= volume_extent(k);
                    } else if (k < 2 && s->wrap[k] && !s->linear)
                        coord[k] = wrapped(coord[k], s->wrap[k]);
                    if (s->apron == SGX535_FS_APRON_COPY || s->apron == SGX535_FS_APRON_BIAS)
                        coord[k] = coord[k] * apron_part(s, k, false) + apron_part(s, k, true);
                    if (x->dim == 3 && !s->linear && s->wrap[k] == SGX535_FS_WRAP_BORDER)
                        coord[k] = fminf(fmaxf(coord[k], 0.0f), 1.0f);
                }
                if (s->stride_levels &&
                    (s->result == SGX535_FS_RESULT_F16X4 || s->result == SGX535_FS_RESULT_F32X4)) {
                    /* The float-chain fixture is 257 square, with exact half texels.
                     * Independent GL reference: lambda = log2(max gradient length). */
                    float length[2] = {0};
                    for (unsigned axis = 0; axis < 2; axis++)
                        for (unsigned channel = 0; channel < 2; channel++) {
                            const float d =
                                257.0f * (v[x->src[channel]][axis ? 2 : 1] - v[x->src[channel]][0]);
                            length[axis] += d * d;
                        }
                    const float lod =
                        log2f(sqrtf(fmaxf(length[0], length[1]))) +
                        (x->comp == SGX535_FS_TEX_BIAS ? modded(v[x->src[2]][p], x->mod[2]) : 0.0f);
                    const float level =
                        fminf((float)s->stride_levels - 1.0f, fmaxf(0.0f, ceilf(lod - 0.5f)));
                    for (unsigned channel = 0; channel < 4; channel++)
                        tex[i][p][channel] = (1.0f + level * 4.0f + (float)channel) / 64.0f;
                } else if (s->depth_levels) {
                    float length[2] = {0}, lod = 0.0f;
                    for (unsigned k = 0; k < 4; k++) {
                        const float d =
                            64.0f * (modded(v[x->src[k & 1u]][1u + (k >> 1)], x->mod[k & 1u]) -
                                     modded(v[x->src[k & 1u]][0], x->mod[k & 1u]));
                        length[k >> 1] += d * d;
                    }
                    if (x->comp)
                        lod = modded(v[x->src[2]][p], x->mod[2]);
                    const bool replaced = x->comp == SGX535_FS_TEX_LOD;
                    (mixed_linear(s, replaced ? lod : 0.5f * log2f(fmaxf(length[0], length[1])),
                                  replaced ? 0.0f : lod)
                         ? bilinear
                         : mixed_nearest)(x->index, coord, modded(v[x->src[r]][p], x->mod[r]),
                                          tex[i][p], weight[i][p]);
                } else if (s->linear && x->dim == 3)
                    trilinear(x->index, coord, tex[i][p], weight[i][p]);
                else if (s->linear)
                    bilinear(x->index, coord, modded(v[x->src[r]][p], x->mod[r]), tex[i][p],
                             weight[i][p]);
                else
                    stored(x->index, coord, x->dim, tex[i][p]);
                if (x->imm && s->compare) {
                    /* outside, a nearest read compares the border depth */
                    if (!s->linear)
                        tex[i][p][0] =
                            shadow_test(s->compare - 1u, modded(v[x->src[r]][p], x->mod[r]),
                                        outside[i][p] ? border_depth(x->index) : tex[i][p][0]);
                    outside[i][p] = false;
                    tex[i][p][1] = tex[i][p][2] = 0.0f, tex[i][p][3] = 1.0f;
                }
                break;
            }
            case SGX535_FS_TEXC: {
                unsigned sel = texture_key->sampler[ir[x->src[0]].index].swizzle[x->comp];
                unsigned ch = sel ? sel - 1u : x->comp;
                const struct sgx535_fs_sampler *s = &texture_key->sampler[ir[x->src[0]].index];
                const float *w = weight[x->src[0]][p];
                if (s->linear &&
                    (s->wrap[0] >= SGX535_FS_WRAP_BORDER || s->wrap[1] >= SGX535_FS_WRAP_BORDER ||
                     s->wrap[2] >= SGX535_FS_WRAP_BORDER))
                    v[i][p] = (ch < 4    ? tex[x->src[0]][p][ch]
                               : ch == 4 ? 0.0f
                                         : w[0]) +
                              w[1] * border_value(ir[x->src[0]].index, x->comp);
                else
                    v[i][p] = outside[x->src[0]][p] ? border_value(ir[x->src[0]].index, x->comp)
                              : ch < 4              ? tex[x->src[0]][p][ch]
                              : ch == 4             ? 0.0f
                                                    : 1.0f;
                break;
            }
            case SGX535_FS_OUTPUT:
                if (x->index < 4)
                    color[p][x->index] = modded(v[x->src[0]][p], x->mod[0]);
                break;
            case SGX535_FS_STORE:
                var[x->index][p] = modded(v[x->src[0]][p], x->mod[0]);
                break;
            case SGX535_FS_KILL:
                if (modded(v[x->src[0]][p], x->mod[0]) != 0.0f)
                    killed[p] = true;
                break;
            case SGX535_FS_LOAD:
                v[i][p] = var[x->index][p];
                break;
            case SGX535_FS_LOCAL_INDEX: { /* an unsigned 16 bits (saturated), under the mask */
                const float f = modded(v[x->src[0]][p], x->mod[0]);
                v[i][p] = (float)((f != f || f < 0.0f ? 0u
                                   : f > 65535.0f     ? 65535u
                                                      : (uint32_t)lrintf(f)) &
                                  x->imm);
                break;
            }
            case SGX535_FS_LOCAL_LOAD:
            case SGX535_FS_LOCAL_STORE: { /* each pixel has an area of its own */
                const uint32_t at = (uint32_t)v[x->src[0]][p] + (x->imm & 0xffffu) / 4u;
                if (at >= (x->imm >> 16) / 4u || at >= 256u)
                    return false;
                if (x->op == SGX535_FS_LOCAL_LOAD)
                    v[i][p] = f32(area[p][at]);
                else
                    area[p][at] = sgx535_sim_bits(modded(v[x->src[1]][p], x->mod[1]));
                break;
            }
            default:
                break;
            }
        }
        switch (x->op) {
        case SGX535_FS_IF:
            if (modded(v[x->src[0]][0], x->mod[0]) == 0.0f) {
                /* to the matching ELSE (and past it) or ENDIF */
                unsigned d = 0;
                for (i++; i < n; i++) {
                    if (ir[i].op == SGX535_FS_IF || ir[i].op == SGX535_FS_LOOP)
                        d++;
                    else if ((ir[i].op == SGX535_FS_ENDIF || ir[i].op == SGX535_FS_ENDLOOP) && d)
                        d--;
                    else if (!d && (ir[i].op == SGX535_FS_ELSE || ir[i].op == SGX535_FS_ENDIF))
                        break;
                }
            }
            break;
        case SGX535_FS_ELSE: {
            unsigned d = 0;
            for (i++; i < n; i++) {
                if (ir[i].op == SGX535_FS_IF || ir[i].op == SGX535_FS_LOOP)
                    d++;
                else if ((ir[i].op == SGX535_FS_ENDIF || ir[i].op == SGX535_FS_ENDLOOP) && d)
                    d--;
                else if (!d && ir[i].op == SGX535_FS_ENDIF)
                    break;
            }
            break;
        }
        case SGX535_FS_LOOP:
            stack[depth++] = i;
            break;
        case SGX535_FS_ENDLOOP:
            i = stack[depth - 1];
            break;
        case SGX535_FS_CONTINUE: {
            /* the innermost loop's top */
            unsigned d = 0;
            uint32_t j = i;
            while (j--) {
                if (ir[j].op == SGX535_FS_ENDLOOP)
                    d++;
                else if (ir[j].op == SGX535_FS_LOOP && !d--)
                    break;
            }
            while (depth && stack[depth - 1] != j)
                depth--;
            i = j;
            break;
        }
        case SGX535_FS_BREAK: {
            unsigned d = 0;
            for (i++; i < n; i++) {
                if (ir[i].op == SGX535_FS_LOOP)
                    d++;
                else if (ir[i].op == SGX535_FS_ENDLOOP && !d--)
                    break;
            }
            depth--;
            break;
        }
        default:
            break;
        }
    }
    for (unsigned p = 0; p < 4; p++) {
        uint32_t w = 0;
        for (unsigned c = 0; c < 4; c++) {
            float f = color[p][c];
            f = f != f ? 0.0f : f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
            w |= (uint32_t)lrintf(f * 255.0f) << (8u * (unsigned)"\2\1\0\3"[c]);
        }
        out[p] = w;
    }
    return true;
}

/* ---- running a program --------------------------------------------------------------- */
static struct sgx535_fs_program body;

/* One past the last instruction that reads the quad's invalid pixels (a gradient or a USE
 * sample): every instruction before it runs on them (no .skipinv); without a branch those after it
 * skip them. */
static uint32_t quad_end(const struct sgx535_fs_program *p)
{
    uint32_t end = 0;
    for (uint32_t k = 0; k < p->instruction_count; k++) {
        char text[128];
        if (sgx535_sim_text(p->words[2u * k], p->words[2u * k + 1u], text, sizeof(text)) &&
            (!strncmp(text, "smp", 3) || !strncmp(text, "fds", 3)))
            end = k + 1u;
    }
    return end;
}
static struct sgx535_fs_variant variant;

static uint32_t constant_word(const struct sgx535_fs_constant *k, const struct sgx535_fs_key *key,
                              const struct inputs *in)
{
    uint32_t w = 0;
    switch (k->kind) {
    case SGX535_FS_CONSTANT_UNIFORM:
        w = in->uniform[k->value];
        break;
    case SGX535_FS_CONSTANT_UNIFORM_INT:
        w = sgx535_sim_bits((float)(int32_t)in->uniform[k->value]);
        break;
    case SGX535_FS_CONSTANT_UNIFORM_BOOL:
        w = sgx535_sim_bits(in->uniform[k->value] ? 1.0f : 0.0f);
        break;
    case SGX535_FS_CONSTANT_VOLUME_SCALE: {
        const unsigned axis = k->value >> 2 & 3u, part = k->value & 3u;
        const float n = (float)padded_n[axis], p = (float)padded_p[axis];
        w = sgx535_sim_bits(part == 0 ? n / p : part == 1 ? 0.5f / p : (n - 0.5f) / p);
        break;
    }
    case SGX535_FS_CONSTANT_APRON:
        w = sgx535_sim_bits(
            apron_part(&key->sampler[k->value >> 2 & 15u], k->value >> 1 & 1u, k->value & 1u));
        break;
    case SGX535_FS_CONSTANT_TEXSIZE:
        w = sgx535_sim_bits(video_sampling
                                ? video_extent(video_sampling, k->value >> 2, k->value & 3u)
                                : volume_extent(k->value & 3u));
        break;
    case SGX535_FS_CONSTANT_LITERAL:
        w = k->value;
        break;
    case SGX535_FS_CONSTANT_UNIFORM_F16X2: /* two binary16 halves, low first */
        for (unsigned h = 0; h < 32u; h += 16u) {
            const uint32_t spec = k->value >> h & 0xffffu;
            w |= (spec == SGX535_FS_F16_ONE    ? 0x3c00u
                  : spec == SGX535_FS_F16_ZERO ? 0u
                                               : sgx535_fs_f32_to_f16(in->uniform[spec]))
                 << h;
        }
        break;
    case SGX535_FS_CONSTANT_TEXTURE:
    case SGX535_FS_CONSTANT_TEXTURE_LOD:
        w = 0x7e000000u | (k->value & ~(SGX535_FS_TEXTURE_EXPLICIT | 3u)) |
            (key->sampler[k->value >> 4 & 15u].result == SGX535_FS_RESULT_U16X4 ? 1u << 16 : 0u);
        break;
    case SGX535_FS_CONSTANT_TEXTURE_DECODE: /* the unit's storage */
        w = 0x7e000000u | (k->value & ~(SGX535_FS_TEXTURE_EXPLICIT | 3u));
        break;
    case SGX535_FS_CONSTANT_BORDER:
        w = sgx535_sim_bits(border_value(k->value >> 2, k->value & 3u));
        break;
    case SGX535_FS_CONSTANT_LOD:
        w = sgx535_sim_bits(mixed_lod[k->value & 3u]);
        break;
    case SGX535_FS_CONSTANT_FRAG_Y:
        w = sgx535_sim_bits(in->height);
        break;
    case SGX535_FS_CONSTANT_FRAG_YSIGN:
        w = sgx535_sim_bits(in->ysign);
        break;
    case SGX535_FS_CONSTANT_FRAG_X:
        w = sgx535_sim_bits(in->origin);
        break;
    case SGX535_FS_CONSTANT_FACING:
        w = in->facing_sense;
        break;
    case SGX535_FS_CONSTANT_LOOP_CAP: /* the model's quad: four pixels */
        w = sgx535_sim_bits((float)sgx535_loop_cap(4u, k->value & 0xffffu));
        break;
    case SGX535_FS_CONSTANT_LOCAL:
        w = LOCAL_VA;
        break;
    }
    return w;
}
/* The draw leaves some work on these inputs to the program (sgx535_fs_compute): no such draw. */
static bool left_to_chip;
static void load(struct sgx535_sim *sim, const struct sgx535_fs_key *key, const struct inputs *in)
{
    memset(sim, 0, sizeof(*sim));
    sim->sample = texel;
    for (uint32_t c = 1; c < body.constant_count; c++)
        sim->sa[c] = constant_word(&body.constant[c], key, in);
    uint32_t value[SGX535_FS_MAX_INPUTS + SGX535_FS_MAX_STEPS];
    for (unsigned k = 0; k < body.work.inputs; k++)
        value[k] = constant_word(&body.work.input[k], key, in);
    left_to_chip = !sgx535_fs_compute(&body.work, value);
    for (unsigned k = 0; k < body.work.steps; k++)
        if (body.work.step[k].sa)
            sim->sa[body.work.step[k].sa] = value[SGX535_FS_MAX_INPUTS + k];
    sim->local = local_mem, sim->local_base = LOCAL_VA, sim->local_words = LOCAL_WORDS;
    memcpy(sim->instance, local_instance, sizeof(local_instance)), sim->pipe = local_pipe;
    /* the epilogue's words as a draw without tests gives them: everything passes */
    {
        static const struct sgx535_fs_feedback none = {
            .depth_func = 7, .stencil_func = 7, .back_func = 7, .alpha_func = 7};
        uint32_t feedback[2];
        sgx535_fs_feedback_words(&none, feedback);
        for (uint32_t c = body.constant_count; c < variant.constant_count; c++)
            if (variant.constant[c].kind == SGX535_FS_CONSTANT_EPILOGUE &&
                variant.constant[c].value != SGX535_FS_BLEND_COLOR)
                sim->sa[c] = feedback[variant.constant[c].value - 1u];
    }
    for (unsigned p = 0; p < 4; p++) {
        sim->pixel[p].g16 = in->back[p];
        for (uint32_t t = 0; t < body.iteration_count; t++) {
            const struct sgx535_fs_iteration *it = &body.iteration[t];
            unsigned issue = it->douti >> 12 & 15u;
            for (unsigned c = 0; c < it->dwords; c++) {
                uint32_t word;
                if (it->texture) {
                    float coord[3] = {in->varying[p][it->douti & 15u][0],
                                      in->varying[p][it->douti & 15u][1], 0};
                    word = texel(NULL, it->sampler, c, coord, 2); /* dword c */
                } else if (issue == 13)
                    word = sgx535_sim_bits(in->frag[p][c]);
                else
                    word = sgx535_sim_bits(in->varying[p][issue][c]);
                sim->pixel[p].pa[it->pa + c] = word;
            }
        }
    }
    (void)key;
}

static void print_words(void)
{
    for (uint32_t i = 0; i < variant.instruction_count; i++) {
        char text[160];
        uint32_t w0 = variant.words[2 * i], w1 = variant.words[2 * i + 1];
        if (!sgx535_sim_text(w0, w1, text, sizeof(text)))
            snprintf(text, sizeof(text), "?");
        printf("%08x %08x %s\n", w0, w1, text);
    }
}

/* The backend's pair rule (unverified: a hardware rule) over the words we emit: an instruction pair
 * (an even index and the next) holds at most one branch (BR or BA) and at most one pcoeff. */
static bool flow_branch(const uint32_t *w)
{
    return (w[1] >> 27) == 31 && (w[1] >> 20 & 3u) == 0 && (w[1] >> 6 & 7u) <= 1u;
}
static bool pcoeff_word(const uint32_t *w)
{
    return (w[1] >> 27) == 31 && (w[1] >> 20 & 3u) == 3 && (w[1] >> 24 & 3u) == 0;
}
static bool pairs_legal(const uint32_t *words, uint32_t count)
{
    for (uint32_t i = 0; i + 1 < count; i += 2) {
        const uint32_t *a = &words[2 * i], *b = &words[2 * i + 2];
        if ((flow_branch(a) && flow_branch(b)) || (pcoeff_word(a) && pcoeff_word(b)))
            return false;
    }
    return true;
}

/* The key's unorm refuses nothing: with every F32 varying of four components marked, a program that
 * compiles without the marks still does, and links with EPILOGUE and with a blend and an alpha test
 * wherever it did. A colour without a byte form is compiled in F32 under the same key. */
static bool unorm_refuses_nothing(const char *name, const struct sgx535_fs_instruction *ir,
                                  uint32_t n, const struct sgx535_fs_key *key,
                                  const struct sgx535_fs_epilogue_key *epilogue)
{
    static struct sgx535_fs_program form[2];
    static struct sgx535_fs_variant linked;
    struct sgx535_fs_epilogue_key epilogues[] = {
        *epilogue,
        {.target = SGX535_FS_TARGET_B8G8R8A8,
         .colormask = 15,
         .blend = 1,
         .rgb_src = SGX535_FS_SRC_ALPHA,
         .rgb_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA,
         .alpha_src = SGX535_FS_ONE,
         .alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA},
        {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15, .alpha_test = 1},
    };
    struct sgx535_fs_key marked = *key, plain = *key;
    plain.unorm = marked.unorm = 0;
    for (unsigned v = 0; v < SGX535_FS_MAX_VARYINGS; v++)
        if (key->varying[v].components == 4 && !key->varying[v].packed)
            marked.unorm |= (uint16_t)(1u << v);
    if (sgx535_fs_compile(ir, n, &plain, &form[0]) != SGX535_FS_OK)
        return true;
    if (sgx535_fs_compile(ir, n, &marked, &form[1]) != SGX535_FS_OK) {
        fprintf(stderr, "%s: only the F32 form compiles\n", name);
        return false;
    }
    for (unsigned e = 0; e < sizeof(epilogues) / sizeof(*epilogues); e++)
        if (sgx535_fs_link(&form[0], &epilogues[e], &linked) == SGX535_FS_OK &&
            sgx535_fs_link(&form[1], &epilogues[e], &linked) != SGX535_FS_OK) {
            fprintf(stderr, "%s: only the F32 form links with epilogue %u\n", name, e);
            return false;
        }
    return true;
}

/* The linked program's code; a discard links as punch-through, whose phase 2 writes the colour. */
static bool run_variant(struct sgx535_sim *sim)
{
    return sgx535_sim_run(sim, variant.words,
                          variant.phase2 ? variant.phase2 : variant.instruction_count) &&
           (!variant.phase2 || sgx535_sim_run(sim, variant.words + 2u * variant.phase2,
                                              variant.instruction_count - variant.phase2));
}
/* The colour, depth and discard of the body alone as the epilogue reads them, a word for each. */
static void body_results(const struct sgx535_sim *sim, unsigned p, uint32_t word[6])
{
    for (unsigned c = 0; c < 6; c++) {
        const struct sgx535_use_operand o = c < 4 ? body.color[c] : body.depth;
        const uint32_t w = o.bank == SGX535_USE_R         ? sim->pixel[p].r[o.number]
                           : o.bank == SGX535_USE_PA      ? sim->pixel[p].pa[o.number]
                           : o.bank == SGX535_USE_SA      ? sim->sa[o.number]
                           : o.number == SGX535_USE_C_ONE ? 0x3f800000u
                           : o.number == 15               ? 0x3e800000u
                                                          : 0u;
        word[c] = (o.mod & SGX535_USE_ABS ? w & 0x7fffffffu : w) ^
                  (o.mod & SGX535_USE_NEG ? 0x80000000u : 0u);
    }
    word[5] = (body.kill != 0xffu && sim->pixel[p].r[body.kill]) ||
              (body.kill_pred && !sim->pixel[p].p[1]);
}
static unsigned computed_programs, computed_draws, computed_left;
/* A program whose work on uniforms the draw does gives the bits of the whole one. */
static bool computed_alike(const char *name, const struct sgx535_fs_instruction *ir, uint32_t n,
                           const struct sgx535_fs_key *key, const struct inputs *in)
{
    static struct sgx535_fs_program form[2];
    static struct sgx535_sim sim[2];
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    struct sgx535_fs_key computing = *key;
    const struct sgx535_fs_program kept = body;
    bool alike = true, left = false;
    computing.compute = 1;
    form[0] = body;
    if (sgx535_fs_compile(ir, n, &computing, &form[1]) != SGX535_FS_OK) {
        fprintf(stderr, "%s: does not compile without its work on uniforms\n", name);
        return false;
    }
    if (!form[1].work.steps)
        return true;
    computed_programs++;
    for (unsigned k = 0; k < 2; k++) {
        body = form[k];
        load(&sim[k], key, in);
        left |= left_to_chip;
        memcpy(code, body.words, 8u * body.instruction_count);
        code[2u * body.instruction_count] = 0;
        code[2u * body.instruction_count + 1u] = 0xf8040140u;
        if (!sgx535_sim_run(&sim[k], code, body.instruction_count + 1u)) {
            fprintf(stderr, "%s: model of form %u: %s\n", name, k, sim[k].error);
            alike = false;
        }
    }
    computed_draws++, computed_left += left;
    for (unsigned p = 0; p < 4 && alike && !left; p++) {
        uint32_t word[2][6];
        for (unsigned k = 0; k < 2; k++)
            body = form[k], body_results(&sim[k], p, word[k]);
        if (memcmp(word[0], word[1], sizeof(word[0]))) {
            fprintf(stderr,
                    "%s: pixel %u: %08x %08x %08x %08x %08x %u whole, "
                    "%08x %08x %08x %08x %08x %u with its work done\n",
                    name, p, word[0][0], word[0][1], word[0][2], word[0][3], word[0][4], word[0][5],
                    word[1][0], word[1][1], word[1][2], word[1][3], word[1][4], word[1][5]);
            alike = false;
        }
    }
    body = kept;
    return alike;
}

/* How many of P's instructions print with TEXT, and the first and last of them. */
static unsigned printed(const struct sgx535_fs_program *p, const char *text, uint32_t *first,
                        uint32_t *last)
{
    unsigned n = 0;
    for (uint32_t k = 0; k < p->instruction_count; k++) {
        char line[160];
        if (!sgx535_sim_text(p->words[2u * k], p->words[2u * k + 1u], line, sizeof(line)) ||
            !strstr(line, text))
            continue;
        if (!n && first)
            *first = k;
        if (last)
            *last = k;
        n++;
    }
    return n;
}
/* Compile, link and compare with the interpreter on ROUNDS random inputs; a quad program again on
 * parts of the quad. */
static bool run(const char *name, const struct sgx535_fs_instruction *ir, uint32_t n,
                const struct sgx535_fs_key *key, unsigned rounds, unsigned *seed)
{
    static const struct sgx535_fs_epilogue_key opaque = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                         .colormask = 15};
    enum sgx535_fs_status status;
    texture_key = key;
    status = sgx535_fs_compile(ir, n, key, &body);
    if (status != SGX535_FS_OK) {
        fprintf(stderr, "%s: compile %d at %u: %s\n", name, status, body.failed_at,
                body.reason ? body.reason : "");
        return false;
    }
    status = sgx535_fs_link(&body, &opaque, &variant);
    if (status != SGX535_FS_OK) {
        fprintf(stderr, "%s: link %d\n", name, status);
        return false;
    }
    if (!unorm_refuses_nothing(name, ir, n, key, &opaque))
        return false;
    if (!pairs_legal(body.words, body.instruction_count) ||
        !pairs_legal(variant.words, variant.instruction_count)) {
        fprintf(stderr, "%s: two branches or two pcoeff in one instruction pair\n", name);
        return false;
    }
    programs++;
    words_total += variant.instruction_count;
    if (dump) {
        print_words();
        return true;
    }
    for (unsigned r = 0; r < rounds; r++) {
        struct inputs in;
        struct sgx535_sim sim;
        uint32_t want[4];
        memset(&in, 0, sizeof(in));
        for (unsigned p = 0; p < 4; p++) {
            for (unsigned v = 0; v < SGX535_FS_MAX_VARYINGS; v++)
                for (unsigned c = 0; c < 4; c++)
                    in.varying[p][v][c] = (float)(rnd(seed) % 2001 - 1000) / 400.0f;
            in.frag[p][0] = 10.5f + (float)(p & 1u);
            in.frag[p][1] = 20.5f + (float)(p >> 1);
            in.frag[p][2] = (float)(rnd(seed) % 1000) / 1000.0f;
            in.frag[p][3] = 1.0f;
            in.back[p] = (unsigned)(rnd(seed) & 1);
        }
        for (unsigned u = 0; u < 64; u++)
            in.uniform[u] = sgx535_sim_bits((float)(rnd(seed) % 2001 - 1000) / 300.0f);
        in.uniform[60] = sgx535_sim_bits((float)(rnd(seed) % 5)); /* loop counts */
        in.uniform[61] = (rnd(seed) & 1) ? ~0u : 0u; /* a bool, Mesa's native-integer true */
        in.uniform[62] = (uint32_t)(rnd(seed) % 6);  /* an int */
        in.height = 64.0f;
        in.ysign = (rnd(seed) & 1) ? -1.0f : 1.0f;
        /* a wide window's stage origin, 0 elsewhere (the key's frag_origin) */
        in.origin = key->frag_origin ? (float)(1 + rnd(seed) % 3) : 0.0f;
        in.facing_sense = (unsigned)(rnd(seed) & 1);
        for (unsigned p = 0; p < 4; p++)
            local_instance[p] = (r * 7u + p * 16u + 3u) % 64u; /* four of the pipe's 64 */
        local_pipe = r & 1u;
        memset(local_mem, 0, sizeof(local_mem));
        bool killed[4] = {false, false, false, false};
        if (!interpret(ir, n, &in, want, killed)) {
            fprintf(stderr, "%s: interpreter ran away\n", name);
            return false;
        }
        load(&sim, key, &in);
        if (!run_variant(&sim)) {
            fprintf(stderr, "%s: model: %s\n", name, sim.error);
            return false;
        }
        for (unsigned p = 0; p < 4; p++) {
            uint32_t got = sim.pixel[p].o[0];
            if (sim.pixel[p].discarded != killed[p]) {
                fprintf(stderr, "%s: round %u pixel %u: discard %d, interpreter %d\n", name, r, p,
                        sim.pixel[p].discarded, killed[p]);
                return false;
            }
            if (killed[p])
                continue;
            for (unsigned c = 0; c < 4; c++) {
                int d = (int)(got >> (8 * c) & 0xffu) - (int)(want[p] >> (8 * c) & 0xffu);
                if (d < -1 || d > 1) {
                    fprintf(stderr, "%s: round %u pixel %u: %08x, interpreter %08x\n", name, r, p,
                            got, want[p]);
                    return false;
                }
            }
        }
        if (!computed_alike(name, ir, n, key, &in))
            return false;
        /* the valid pixels of a partly covered quad get the same, whatever the others' registers
         * held before */
        if (!body.uses_derivatives)
            continue;
        static struct sgx535_sim part;
        load(&part, key, &in);
        for (unsigned p = 0; p < 4; p++) {
            part.invalid[p] = (r % 15u + 1u) >> p & 1u;
            for (unsigned k = 0; part.invalid[p] && k < 128; k++)
                part.pixel[p].r[k] = 0x7fc0a5a4u; /* a NaN, and no address of an area */
        }
        if (!run_variant(&part)) {
            fprintf(stderr, "%s: model of a part of the quad: %s\n", name, part.error);
            return false;
        }
        for (unsigned p = 0; p < 4; p++)
            if (!part.invalid[p] && (part.pixel[p].discarded != sim.pixel[p].discarded ||
                                     part.pixel[p].o[0] != sim.pixel[p].o[0])) {
                fprintf(stderr, "%s: round %u pixel %u: %08x in a part of the quad, %08x in all\n",
                        name, r, p, part.pixel[p].o[0], sim.pixel[p].o[0]);
                return false;
            }
    }
    return true;
}

/* ---- programs -------------------------------------------------------------------------- */
#define I(...) ((struct sgx535_fs_instruction){__VA_ARGS__})
struct builder {
    struct sgx535_fs_instruction ir[SGX535_FS_MAX_INSTRUCTIONS];
    uint32_t n;
};
static uint16_t add(struct builder *b, struct sgx535_fs_instruction x)
{
    b->ir[b->n] = x;
    return (uint16_t)b->n++;
}
static uint16_t op1(struct builder *b, uint8_t op, uint16_t a)
{
    return add(b, I(.op = op, .src = {a}));
}
static uint16_t op2(struct builder *b, uint8_t op, uint16_t a, uint16_t c)
{
    return add(b, I(.op = op, .src = {a, c}));
}
static uint16_t constf(struct builder *b, float f)
{
    return add(b, I(.op = SGX535_FS_CONST, .imm = sgx535_sim_bits(f)));
}
static void outputs(struct builder *b, uint16_t r, uint16_t g, uint16_t bl, uint16_t a)
{
    uint16_t c[4] = {r, g, bl, a};
    for (unsigned k = 0; k < 4; k++)
        add(b, I(.op = SGX535_FS_OUTPUT, .index = (uint16_t)k, .src = {c[k]}));
}
/* The four channels of the read TEX. The pinned words are those of the last channel first; as
 * arguments of one call their order would be the host compiler's. */
static void texel_outputs(struct builder *b, uint16_t tex)
{
    uint16_t c[4];
    for (unsigned k = 4; k-- > 0;)
        c[k] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex}));
    outputs(b, c[0], c[1], c[2], c[3]);
}

static struct sgx535_fs_key key4(void)
{
    struct sgx535_fs_key k;
    memset(&k, 0, sizeof(k));
    for (unsigned v = 0; v < 4; v++)
        k.varying[v] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 4, 0};
    k.varying[3].interp = SGX535_FS_FLAT;
    return k;
}

static void derivative_quad(struct builder *b, unsigned *seed)
{
    struct sgx535_fs_key key = {.varying = {{SGX535_FS_SMOOTH, 2, 0}}};
    struct sgx535_sim sim;
    struct inputs in = {.height = 64.0f, .ysign = -1.0f};
    unsigned axes = 0;
    b->n = 0;
    uint16_t x = add(b, I(.op = SGX535_FS_INPUT, .comp = 0));
    uint16_t y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
    uint16_t sign = add(b, I(.op = SGX535_FS_UNIFORM, .index = 0));
    uint16_t dy_input = op2(b, SGX535_FS_MUL, y, sign);
    uint16_t dx = op1(b, SGX535_FS_DDX, x), dy = op1(b, SGX535_FS_DDY, dy_input);
    outputs(b, dx, dy, constf(b, 0.0f), constf(b, 1.0f));
    CHECK(run("straight-line derivative quad", b->ir, b->n, &key, 0, seed));
    CHECK(body.uses_derivatives);
    for (uint32_t i = 0; i < body.instruction_count; i++) {
        uint32_t lo = body.words[2u * i], hi = body.words[2u * i + 1u];
        if (hi >> 27 != 4)
            continue;
        unsigned axis = hi >> 9 & 3u, src = lo & 127u;
        CHECK(axis < 2 && !(axes & 1u << axis));
        axes |= 1u << axis;
        CHECK(!(hi & ((1u << 23) | (1u << 20) | (3u << 16) | (1u << 19) | 3u)));
        CHECK(src == (lo >> 7 & 127u));
        CHECK((lo >> 28) == (axis ? 0u : 0xau));
        if (axis) {
            CHECK(src != (lo >> 21 & 127u));
            unsigned producers = 0;
            for (uint32_t j = 0; j < i; j++) {
                uint32_t p0 = body.words[2u * j], p1 = body.words[2u * j + 1u];
                if (p1 >> 27 == 0 && (p0 >> 21 & 127u) == src) {
                    CHECK(!(p1 & ((1u << 23) | (1u << 19) | 3u)));
                    producers++;
                }
            }
            CHECK(producers == 1);
        }
    }
    CHECK(axes == 3);
    for (unsigned p = 0; p < 4; p++) {
        in.varying[p][0][0] = 0.25f * (float)(p & 1u);
        in.varying[p][0][1] = 0.75f - 0.5f * (float)(p >> 1);
    }
    in.uniform[0] = sgx535_sim_bits(-1.0f);
    load(&sim, &key, &in);
    CHECK(sgx535_sim_run(&sim, variant.words, variant.instruction_count));
    for (unsigned p = 0; p < 4; p++)
        CHECK(sim.pixel[p].o[0] == 0xff408000u);
    /* Coarse: one gradient per quad from the top-left pixel (fdsx TR - TL, fdsy BL - TL),
     * as measured on the Dell; per-row/per-column gradients would give the
     * bottom row dx 0.375 and the right column dy 0.25. Model and IR reference agree. */
    static const float cx[4] = {0.0f, 0.25f, 0.125f, 0.5f}, cy[4] = {0.75f, 0.5f, 0.25f, 0.25f};
    uint32_t ref[4];
    bool killed[4] = {false, false, false, false}; /* interpret() only sets a kill */
    for (unsigned p = 0; p < 4; p++) {
        in.varying[p][0][0] = cx[p];
        in.varying[p][0][1] = cy[p];
    }
    load(&sim, &key, &in);
    CHECK(sgx535_sim_run(&sim, variant.words, variant.instruction_count));
    CHECK(interpret(b->ir, b->n, &in, ref, killed));
    for (unsigned p = 0; p < 4; p++)
        CHECK(sim.pixel[p].o[0] == 0xff408000u && ref[p] == 0xff408000u && !killed[p]);
}

/* Nonlinear and modified producers keep every quad lane available, including
 * when several gradients and their results are live together. */
static void derivative_expressions(struct builder *b, unsigned *seed)
{
    struct sgx535_fs_key key = {.varying = {{SGX535_FS_SMOOTH, 2, 0}, {SGX535_FS_SMOOTH, 1, 0}}};
    b->n = 0;
    uint16_t x = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
    uint16_t y = add(b, I(.op = SGX535_FS_INPUT, .index = 1));
    uint16_t sign = add(b, I(.op = SGX535_FS_UNIFORM, .index = 5));
    uint16_t abs_x = add(b, I(.op = SGX535_FS_MOV, .src = {x}, .mod = {SGX535_USE_ABS}));
    uint16_t yy = op2(b, SGX535_FS_MUL, y, y);
    uint16_t oriented = op2(b, SGX535_FS_MUL, yy, sign);
    uint16_t dx = op1(b, SGX535_FS_DDX, abs_x);
    uint16_t dy = op1(b, SGX535_FS_DDY, oriented);
    uint16_t neg_dx = add(b, I(.op = SGX535_FS_DDX, .src = {x}, .mod = {SGX535_USE_NEG}));
    uint16_t abs_dy =
        add(b, I(.op = SGX535_FS_DDY, .src = {oriented}, .mod = {SGX535_USE_NEG | SGX535_USE_ABS}));
    outputs(b, dx, dy, neg_dx, abs_dy);
    CHECK(run("straight-line derivative expressions", b->ir, b->n, &key, 64, seed));
    CHECK(body.uses_derivatives);
    unsigned gradients = 0;
    for (uint32_t i = 0; i < body.instruction_count; i++) {
        uint32_t lo = body.words[2u * i], hi = body.words[2u * i + 1u];
        CHECK(!(hi & (1u << 23)));
        if (hi >> 27 != 4)
            continue;
        ++gradients;
        CHECK(!(hi & (1u << 20)));
        CHECK((lo & 127u) == (lo >> 7 & 127u));
        if (!(lo >> 28))
            CHECK((lo & 127u) != (lo >> 21 & 127u));
    }
    CHECK(gradients == 4);
}

static void mixed_derivative_texture(struct builder *b, unsigned *seed)
{
    static const char *const name[] = {
        "mixed computed derivatives and texture", "mixed texture preserves an output input",
        "mixed texture preserves a later input", "mixed texture preserves another varying",
        "mixed samples wait before primary reuse"};
    struct sgx535_fs_key key = key4();
    key.varying[0].components = 2;
    for (unsigned form = 0; form < 5; form++) {
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                       y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)), quarter = constf(b, 0.25f),
                       one = constf(b, 1),
                       qx = op2(b, SGX535_FS_ADD, x,
                                op2(b, SGX535_FS_MUL, quarter, op2(b, SGX535_FS_MUL, x, x))),
                       qy = op2(b, SGX535_FS_ADD, y,
                                op2(b, SGX535_FS_MUL, quarter, op2(b, SGX535_FS_MUL, y, y))),
                       u = op2(b, SGX535_FS_ADD, quarter, op2(b, SGX535_FS_MUL, quarter, qx)),
                       v = op2(b, SGX535_FS_ADD, quarter, op2(b, SGX535_FS_MUL, quarter, qy)),
                       tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {u, v})),
                       second = form == 4 ? add(b, I(.op = SGX535_FS_TEX, .index = 1, .dim = 2,
                                                     .src = {qx, qy}))
                                          : one,
                       dx = op1(b, SGX535_FS_DDX, qx), dy = op1(b, SGX535_FS_DDY, qy),
                       sample = add(b, I(.op = SGX535_FS_TEXC, .src = {tex}));
        uint16_t alpha = one;
        if (form == 2 || form == 3)
            alpha = add(b, I(.op = SGX535_FS_INPUT, .index = form == 3 ? 1 : 0));
        else if (form == 4)
            alpha = add(b, I(.op = SGX535_FS_TEXC, .src = {second}));
        outputs(b, form == 1 ? x : dx, dy, sample, alpha);
        unsigned second_seed = 1;
        CHECK(run(name[form], b->ir, b->n, &key,
                  form == 0   ? 64
                  : form >= 3 ? 32
                              : 16,
                  form == 4 ? &second_seed : seed));
        CHECK(body.primary == (form == 3 ? 6u : 2u) && body.uses_derivatives);
        unsigned samples = 0, waits = 0, primary_writes = 0;
        bool pending = false;
        for (uint32_t i = 0; i < body.instruction_count; i++) {
            const uint32_t hi = body.words[2u * i + 1u];
            if (hi >> 27 == 28) {
                if (form != 1 && form != 2)
                    CHECK((hi & 0x00940004u) == 4u); /* PA, helper lanes, no sync */
                samples++;
                pending = true;
            } else if (hi == 0xf9200000u) {
                pending = false;
                waits++;
            } else if (form == 4 && hi >> 27 <= 9 && (hi & 3u) == 2u && !(hi & (1u << 19))) {
                CHECK(!pending); /* no PA overwrite while the first sample owns it */
                primary_writes++;
            }
        }
        CHECK(samples == (form == 4 ? 2u : 1u));
        if (form == 4)
            CHECK(waits == 2 && primary_writes == 4);
    }
}

static void fixed_programs(unsigned *seed)
{
    struct sgx535_fs_key key = key4();
    struct builder *b = calloc(1, sizeof(*b));
    uint16_t x, y, z, w, t, u, i, cond, acc;

    /* gl_FragColor = varying 0 */
    for (unsigned c = 0; c < 4; c++)
        add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = (uint8_t)c));
    outputs(b, 0, 1, 2, 3);
    CHECK(run("copy", b->ir, b->n, &key, 8, seed));
    CHECK(body.primary == 4 && body.iteration_count == 1 && body.iteration[0].douti == 0x0dc0000fu);
    CHECK(variant.instruction_count == 2); /* two packs, EMGD's */

    /* arithmetic, modifiers, uniforms, literals */
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0));
    y = add(b, I(.op = SGX535_FS_UNIFORM, .index = 3));
    z = add(b, I(.op = SGX535_FS_ADD, .src = {x, y}, .mod = {SGX535_USE_NEG, SGX535_USE_ABS}));
    w = add(b, I(.op = SGX535_FS_MAD, .src = {y, z, constf(b, 0.375f)}));
    t = op1(b, SGX535_FS_FRACT, w);
    u = op1(b, SGX535_FS_RCP,
            add(b, I(.op = SGX535_FS_MAX, .src = {z, constf(b, 0.5f)}, .mod = {SGX535_USE_ABS})));
    outputs(b, t, op1(b, SGX535_FS_FRACT, u), op2(b, SGX535_FS_MUL, y, y), constf(b, 1.0f));
    CHECK(run("alu", b->ir, b->n, &key, 64, seed));

    /* compare and select, exp/log/rsq */
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1));
    y = add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = 3));
    cond = op2(b, SGX535_FS_SLT, x, y);
    z = add(b, I(.op = SGX535_FS_SEL, .src = {cond, x, y}, .mod = {0, SGX535_USE_NEG}));
    w = op1(b, SGX535_FS_EXP2, op2(b, SGX535_FS_MIN, z, constf(b, 3.0f)));
    t = op1(b, SGX535_FS_LOG2,
            op2(b, SGX535_FS_MAX,
                add(b, I(.op = SGX535_FS_MOV, .src = {y}, .mod = {SGX535_USE_ABS})),
                constf(b, 0.25f)));
    u = op1(b, SGX535_FS_RSQ,
            op2(b, SGX535_FS_ADD,
                add(b, I(.op = SGX535_FS_MOV, .src = {x}, .mod = {SGX535_USE_ABS})),
                constf(b, 1.0f)));
    outputs(b, op1(b, SGX535_FS_FRACT, w), op1(b, SGX535_FS_FRACT, t), u,
            op2(b, SGX535_FS_SEQ, op2(b, SGX535_FS_SGE, x, y),
                op2(b, SGX535_FS_SNE, cond, constf(b, 1.0f))));
    CHECK(run("compare", b->ir, b->n, &key, 64, seed));

    /* derivatives of a varying, of a uniform, and of a product */
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
    y = add(b, I(.op = SGX535_FS_UNIFORM, .index = 1));
    z = op2(b, SGX535_FS_MUL, x, x);
    outputs(b, op1(b, SGX535_FS_FRACT, op1(b, SGX535_FS_DDX, x)),
            op1(b, SGX535_FS_FRACT, op1(b, SGX535_FS_DDY, z)), op1(b, SGX535_FS_DDX, y),
            op1(b, SGX535_FS_FRACT,
                add(b, I(.op = SGX535_FS_DDY, .src = {x}, .mod = {SGX535_USE_NEG}))));
    CHECK(run("derivatives", b->ir, b->n, &key, 32, seed));
    CHECK(body.uses_derivatives);
    for (uint32_t k = 0, end = quad_end(&body); k < end; k++)
        CHECK(!(body.words[2 * k + 1] >> 23 & 1) || (body.words[2 * k + 1] >> 27) == 9);
    /* the last output's fract follows the last gradient: it skips the invalid pixels */
    CHECK(quad_end(&body) < body.instruction_count &&
          body.words[2u * body.instruction_count - 1u] >> 23 & 1);
    derivative_quad(b, seed);
    derivative_expressions(b, seed);
    mixed_derivative_texture(b, seed);

    /* textures: a direct read, a dependent read with bias, a 3D read */
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0));
    y = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1));
    t = add(b, I(.op = SGX535_FS_TEX, .index = 2, .dim = 2, .src = {x, y}));
    z = op2(b, SGX535_FS_MUL, x, add(b, I(.op = SGX535_FS_UNIFORM, .index = 0)));
    u = add(b, I(.op = SGX535_FS_TEX, .index = 5, .dim = 2, .comp = SGX535_FS_TEX_BIAS,
                 .src = {z, y, constf(b, 1.0f)}));
    w = add(b, I(.op = SGX535_FS_TEX, .index = 7, .dim = 3, .comp = SGX535_FS_TEX_LOD,
                 .src = {y, z, x, constf(b, 2.0f)}));
    outputs(b, add(b, I(.op = SGX535_FS_TEXC, .comp = 0, .src = {t})),
            add(b, I(.op = SGX535_FS_TEXC, .comp = 1, .src = {u})),
            add(b, I(.op = SGX535_FS_TEXC, .comp = 2, .src = {w})),
            add(b, I(.op = SGX535_FS_TEXC, .comp = 3, .src = {t})));
    CHECK(run("textures", b->ir, b->n, &key, 32, seed));
    CHECK(body.iteration_count >= 1 && body.iteration[body.iteration_count - 1].texture == 1 &&
          body.iteration[body.iteration_count - 1].douti == 0x0c00f101u);

    /* four direct reads of one varying, units 0-3: their results a dword
     * apart from pa0, as EMGD's multi-unit draws read them */
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0));
    y = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1));
    t = add(b, I(.op = SGX535_FS_TEX, .index = 0, .dim = 2, .src = {x, y}));
    u = add(b, I(.op = SGX535_FS_TEX, .index = 1, .dim = 2, .src = {x, y}));
    w = add(b, I(.op = SGX535_FS_TEX, .index = 2, .dim = 2, .src = {x, y}));
    z = add(b, I(.op = SGX535_FS_TEX, .index = 3, .dim = 2, .src = {x, y}));
    outputs(b, add(b, I(.op = SGX535_FS_TEXC, .comp = 0, .src = {t})),
            add(b, I(.op = SGX535_FS_TEXC, .comp = 1, .src = {u})),
            add(b, I(.op = SGX535_FS_TEXC, .comp = 2, .src = {w})),
            add(b, I(.op = SGX535_FS_TEXC, .comp = 3, .src = {z})));
    CHECK(run("direct reads", b->ir, b->n, &key, 32, seed));
    CHECK(body.iteration_count == 4 && body.primary == 4);
    for (uint32_t k = 0; k < 4; k++)
        CHECK(body.iteration[k].texture == 1 && body.iteration[k].sampler == k &&
              body.iteration[k].pa == k && body.iteration[k].douti == 0x0c00f101u);

    /* a biased read of a varying's own components reads them where the
     * pixel PDS put them (EMGD's smp2dbias pa0): the smp (hardware opcode
     * 0x1c) is the program's first instruction, no copy before it */
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0));
    y = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1));
    t = add(b, I(.op = SGX535_FS_TEX, .index = 2, .dim = 2, .comp = SGX535_FS_TEX_BIAS,
                 .src = {x, y, constf(b, 1.0f)}));
    outputs(b, add(b, I(.op = SGX535_FS_TEXC, .comp = 0, .src = {t})),
            add(b, I(.op = SGX535_FS_TEXC, .comp = 1, .src = {t})),
            add(b, I(.op = SGX535_FS_TEXC, .comp = 2, .src = {t})), constf(b, 1.0f));
    CHECK(run("biased read", b->ir, b->n, &key, 32, seed));
    CHECK(body.instruction_count > 1 && body.words[1] >> 27 == 0x1cu);

    /* a biased read takes the quad's gradient of its coordinates: computed
     * ones (and what feeds them) run in every instance, no .skipinv (the
     * biased SMP computes gradients); an explicit LOD needs none */
    for (unsigned lod = 0; lod < 2; lod++) {
        b->n = 0;
        x = op2(b, SGX535_FS_MUL, add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0)),
                add(b, I(.op = SGX535_FS_UNIFORM, .index = 0)));
        y = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1));
        t = add(b, I(.op = SGX535_FS_TEX, .index = 2, .dim = 2,
                     .comp = lod ? SGX535_FS_TEX_LOD : SGX535_FS_TEX_BIAS,
                     .src = {x, y, constf(b, 1.0f)}));
        outputs(b, add(b, I(.op = SGX535_FS_TEXC, .comp = 0, .src = {t})),
                add(b, I(.op = SGX535_FS_TEXC, .comp = 1, .src = {t})),
                add(b, I(.op = SGX535_FS_TEXC, .comp = 2, .src = {t})), constf(b, 1.0f));
        CHECK(run(lod ? "explicit LOD read of computed coordinates"
                      : "biased read of computed coordinates",
                  b->ir, b->n, &key, 32, seed));
        CHECK(!body.uses_derivatives == !!lod);
        for (uint32_t k = 0, end = quad_end(&body); !lod && k < end; k++)
            CHECK(!(body.words[2 * k + 1] >> 23 & 1) || (body.words[2 * k + 1] >> 27) == 9);
    }

    /* uniform IF/ELSE with a VAR merge, nested in a loop counted by a uniform */
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
    y = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {constf(b, 0.0f)}));
    add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {x}));
    add(b, I(.op = SGX535_FS_LOOP));
    i = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
    cond = op2(b, SGX535_FS_SGE, i, y);
    add(b, I(.op = SGX535_FS_IF, .src = {cond}));
    add(b, I(.op = SGX535_FS_BREAK));
    add(b, I(.op = SGX535_FS_ENDIF));
    acc = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
    add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SLT, i, constf(b, 2.0f))}));
    add(b, I(.op = SGX535_FS_STORE, .index = 1,
             .src = {
                 add(b, I(.op = SGX535_FS_MAD, .src = {acc, constf(b, 1.25f), constf(b, 0.5f)}))}));
    add(b, I(.op = SGX535_FS_ELSE));
    add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {op2(b, SGX535_FS_MUL, acc, acc)}));
    add(b, I(.op = SGX535_FS_ENDIF));
    add(b,
        I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_ADD, i, constf(b, 1.0f))}));
    add(b, I(.op = SGX535_FS_ENDLOOP));
    acc = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
    outputs(b, op1(b, SGX535_FS_FRACT, acc), op1(b, SGX535_FS_FRACT, x),
            add(b, I(.op = SGX535_FS_LOAD, .index = 0)), constf(b, 0.5f));
    CHECK(run("loop", b->ir, b->n, &key, 64, seed));

    /* gl_FragCoord, gl_FrontFacing, a flat varying */
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_SYSTEM, .index = SGX535_FS_FRAG_X));
    y = add(b, I(.op = SGX535_FS_SYSTEM, .index = SGX535_FS_FRAG_Y));
    z = add(b, I(.op = SGX535_FS_SYSTEM, .index = SGX535_FS_FRONT_FACING));
    w = add(b, I(.op = SGX535_FS_INPUT, .index = 3, .comp = 2));
    outputs(b, op2(b, SGX535_FS_MUL, x, constf(b, 1.0f / 32.0f)),
            op2(b, SGX535_FS_MUL, y, constf(b, 1.0f / 64.0f)), z, op1(b, SGX535_FS_FRACT, w));
    CHECK(run("system", b->ir, b->n, &key, 32, seed));
    CHECK(body.iteration_count == 2 && body.iteration[0].douti == 0x09c0300fu &&
          body.iteration[1].douti == 0x0dc0d00fu);
    /* a target at a window column other than 0 (a wide window's stage): x adds the origin, one
     * FMAD more; any other target reads the position register as it is */
    {
        const uint32_t plain = body.instruction_count;
        key.frag_origin = 1;
        CHECK(run("system-origin", b->ir, b->n, &key, 32, seed));
        CHECK(body.instruction_count == plain + 1u);
        key.frag_origin = 0;
    }

    /* refusals */
    b->n = 0;
    add(b, I(.op = SGX535_FS_IF, .src = {0}));
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_ARGUMENT);
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
    add(b, I(.op = SGX535_FS_IF, .src = {x}));
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_ARGUMENT);
    b->n = 0;
    add(b, I(.op = SGX535_FS_INPUT, .index = 7, .comp = 0));
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_ARGUMENT);
    b->n = 0;
    add(b, I(.op = SGX535_FS_BREAK));
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_ARGUMENT);
    /* a sampler that the key does not have */
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT));
    add(b, I(.op = SGX535_FS_TEX, .index = 60000, .dim = 2, .comp = SGX535_FS_TEX_LOD,
             .src = {x, x, x}));
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) != SGX535_FS_OK);
    /* three coordinates, a LOD and a comparator: five sources of four */
    b->n = 0;
    add(b, I(.op = SGX535_FS_CONST));
    add(b, I(.op = SGX535_FS_TEX, .dim = 3, .comp = SGX535_FS_TEX_LOD, .imm = 1));
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED && body.reason &&
          !strcmp(body.reason, "texture form"));
    /* 70 values alive at once exceed the 64 temporaries */
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
    for (unsigned k = 0; k < 70; k++)
        op2(b, SGX535_FS_MUL, x, constf(b, (float)k + 2.0f));
    t = constf(b, 0.0f);
    for (unsigned k = 0; k < 70; k++)
        t = op2(b, SGX535_FS_ADD, t, (uint16_t)(2 + 2 * k));
    outputs(b, t, t, t, t);
    sgx535_fs_no_spill = true;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_LIMIT);
    sgx535_fs_no_spill = false;
    /* spilled to the local area, it compiles (temps_spill runs such a program) */
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    free(b);
}

/* Random straight-line and uniform-flow programs. */
static void random_programs(unsigned count, unsigned *seed)
{
    struct sgx535_fs_key key = key4();
    struct builder *b = calloc(1, sizeof(*b));
    for (unsigned k = 0; k < count; k++) {
        uint16_t vals[256], nv = 0;
        char name[32];
        unsigned length = 8u + (unsigned)rnd(seed) % 40u;
        b->n = 0;
        for (unsigned v = 0; v < 3; v++)
            vals[nv++] = add(b, I(.op = SGX535_FS_INPUT, .index = (uint16_t)v,
                                  .comp = (uint8_t)(rnd(seed) % 4)));
        vals[nv++] = add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(rnd(seed) % 16)));
        vals[nv++] = constf(b, (float)(rnd(seed) % 100) / 37.0f);
        for (unsigned s = 0; s < length && nv < 250; s++) {
            uint16_t a = vals[rnd(seed) % nv], c = vals[rnd(seed) % nv], d = vals[rnd(seed) % nv];
            uint8_t m0 = (uint8_t)(rnd(seed) % 4 == 0 ? rnd(seed) % 4 : 0);
            uint16_t r;
            switch (rnd(seed) % 14) {
            case 0:
                r = add(b, I(.op = SGX535_FS_ADD, .src = {a, c}, .mod = {m0}));
                break;
            case 1:
                r = add(b, I(.op = SGX535_FS_MUL, .src = {a, c}, .mod = {0, m0}));
                break;
            case 2:
                r = add(b, I(.op = SGX535_FS_MAD, .src = {a, c, d}, .mod = {m0, 0, m0}));
                break;
            case 3:
                r = op2(b, rnd(seed) & 1 ? SGX535_FS_MIN : SGX535_FS_MAX, a, c);
                break;
            case 4:
                r = op1(b, SGX535_FS_RCP,
                        add(b, I(.op = SGX535_FS_MAX, .src = {a, constf(b, 0.25f)},
                                 .mod = {SGX535_USE_ABS})));
                break;
            case 5:
                r = op1(b, SGX535_FS_RSQ,
                        add(b, I(.op = SGX535_FS_MAX, .src = {a, constf(b, 0.25f)},
                                 .mod = {SGX535_USE_ABS})));
                break;
            case 6:
                r = op1(b, SGX535_FS_LOG2,
                        add(b, I(.op = SGX535_FS_MAX, .src = {a, constf(b, 0.25f)},
                                 .mod = {SGX535_USE_ABS})));
                break;
            case 7:
                r = op1(b, SGX535_FS_EXP2, op2(b, SGX535_FS_MIN, a, constf(b, 4.0f)));
                break;
            case 8:
                r = add(b, I(.op = SGX535_FS_FRACT, .src = {a}, .mod = {m0}, .imm = s & 1u));
                break;
            case 9:
                r = op2(b, (uint8_t)(SGX535_FS_SLT + rnd(seed) % 4), a, c);
                break;
            case 10:
                r = add(b, I(.op = SGX535_FS_SEL, .src = {op2(b, SGX535_FS_SLT, a, c), c, d},
                             .mod = {0, m0, 0}));
                break;
            case 11:
                r = op1(b, rnd(seed) & 1 ? SGX535_FS_DDX : SGX535_FS_DDY, a);
                break;
            case 12: {
                uint16_t t = add(b, I(.op = SGX535_FS_TEX, .index = (uint16_t)(rnd(seed) % 4),
                                      .dim = 2, .src = {a, c}));
                r = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)(rnd(seed) % 4), .src = {t}));
                break;
            }
            default:
                r = add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(rnd(seed) % 32)));
                break;
            }
            vals[nv++] = r;
        }
        outputs(b, op1(b, SGX535_FS_FRACT, vals[nv - 1]), op1(b, SGX535_FS_FRACT, vals[nv - 2]),
                op1(b, SGX535_FS_FRACT, vals[rnd(seed) % nv]), vals[rnd(seed) % nv]);
        snprintf(name, sizeof(name), "random %u", k);
        CHECK(run(name, b->ir, b->n, &key, 16, seed));
    }
    free(b);
}

/* ---- the epilogue against GL's per-fragment operations -------------------------------- */

static unsigned epilogue_variants, epilogue_cases, epilogue_punchthrough;

/* GL 2.1's blend factor (table 4.1) for component C of source S, destination
 * D and constant K, all in [0, 1]. */
static double gl_factor(uint8_t f, unsigned c, const double s[4], const double d[4],
                        const double k[4])
{
    switch (f) {
    case SGX535_FS_ZERO:
        return 0;
    case SGX535_FS_ONE:
        return 1;
    case SGX535_FS_SRC_COLOR:
        return s[c];
    case SGX535_FS_ONE_MINUS_SRC_COLOR:
        return 1 - s[c];
    case SGX535_FS_DST_COLOR:
        return d[c];
    case SGX535_FS_ONE_MINUS_DST_COLOR:
        return 1 - d[c];
    case SGX535_FS_SRC_ALPHA:
        return s[3];
    case SGX535_FS_ONE_MINUS_SRC_ALPHA:
        return 1 - s[3];
    case SGX535_FS_DST_ALPHA:
        return d[3];
    case SGX535_FS_ONE_MINUS_DST_ALPHA:
        return 1 - d[3];
    case SGX535_FS_CONSTANT_COLOR:
        return k[c];
    case SGX535_FS_ONE_MINUS_CONSTANT_COLOR:
        return 1 - k[c];
    case SGX535_FS_CONSTANT_ALPHA:
        return k[3];
    case SGX535_FS_ONE_MINUS_CONSTANT_ALPHA:
        return 1 - k[3];
    default: /* SRC_ALPHA_SATURATE */
        return c == 3 ? 1 : fmin(s[3], 1 - d[3]);
    }
}

/* The body: COLOR0 from four uniforms; DEPTH and KILL as asked. */
static void epilogue_body(struct builder *b, bool kill, bool depth)
{
    b->n = 0;
    for (unsigned c = 0; c < 4; c++)
        add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)c));
    if (kill)
        add(b, I(.op = SGX535_FS_KILL, .src = {add(b, I(.op = SGX535_FS_UNIFORM, .index = 4))}));
    outputs(b, 0, 1, 2, 3);
    if (depth)
        add(b, I(.op = SGX535_FS_OUTPUT, .index = SGX535_FS_DEPTH,
                 .src = {add(b, I(.op = SGX535_FS_UNIFORM, .index = 5))}));
}

/* Run the variant on one quad: uniforms, the target's bytes, the blend colour
 * and feedback words; returns o0 of pixel 0 (the target where it was
 * discarded) and its discard and depth. Phase 2 runs after phase 1, on the
 * same PA (the model runs it for every pixel). */
static bool epilogue_run(const float src[4], uint32_t target, uint32_t blend_color,
                         const uint32_t feedback[2], float kill, float depth, uint32_t *out,
                         bool *discarded, float *got_depth)
{
    struct sgx535_sim sim;
    if (dump)
        print_words();
    memset(&sim, 0, sizeof(sim));
    sim.sample = texel;
    for (uint32_t c = 1; c < variant.constant_count; c++) {
        const struct sgx535_fs_constant *k = &variant.constant[c];
        if (k->kind == SGX535_FS_CONSTANT_UNIFORM)
            sim.sa[c] = sgx535_sim_bits(k->value < 4    ? src[k->value]
                                        : k->value == 4 ? kill
                                                        : depth);
        else if (k->kind == SGX535_FS_CONSTANT_LITERAL)
            sim.sa[c] = k->value;
        else if (k->kind == SGX535_FS_CONSTANT_EPILOGUE)
            sim.sa[c] = k->value == SGX535_FS_BLEND_COLOR ? blend_color : feedback[k->value - 1u];
    }
    for (unsigned p = 0; p < 4; p++)
        sim.pixel[p].o[0] = target;
    if (!sgx535_sim_run(&sim, variant.words,
                        variant.phase2 ? variant.phase2 : variant.instruction_count) ||
        (variant.phase2 && !sgx535_sim_run(&sim, variant.words + 2u * variant.phase2,
                                           variant.instruction_count - variant.phase2))) {
        fprintf(stderr, "epilogue: model: %s\n", sim.error);
        return false;
    }
    *out = sim.pixel[0].discarded ? target : sim.pixel[0].o[0];
    /* ISP UPASSCTL gates tile bytes independently of the USE output. */
    for (unsigned c = 0; c < 4; c++)
        if (!((uint32_t)variant.colormask >> c & 1u)) {
            const uint32_t mask = 0xffu << (8u * (unsigned)"\2\1\0\3"[c]);
            /* a program that writes some channels alone keeps the others itself */
            CHECK(!variant.colormask || sim.pixel[0].discarded || !((*out ^ target) & mask));
            *out = (*out & ~mask) | (target & mask);
        }
    *discarded = sim.pixel[0].discarded;
    *got_depth = sim.pixel[0].depth;
    return true;
}

static uint32_t bgra(const unsigned char rgba[4])
{
    return rgba[2] | (uint32_t)rgba[1] << 8 | (uint32_t)rgba[0] << 16 | (uint32_t)rgba[3] << 24;
}

/* The key's alpha_translucent: one phase of pass type 1 with no pcoeff, ZABS issue or
 * feedback; every function and colour mask writes the colour where the test passes and keeps
 * the target where it fails. A blended key, a logic op, a discard or a depth output ignores the
 * bit, and a key without colour omits the task. */
static void alpha_translucent_links(struct builder *b, const struct sgx535_fs_key *key)
{
    unsigned state = 11, *seed = &state;
    epilogue_body(b, false, false);
    CHECK(sgx535_fs_compile(b->ir, b->n, key, &body) == SGX535_FS_OK);
    for (unsigned func = 0; func < 8; func++)
        for (unsigned r = 0; r < 32; r++) {
            struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                               .colormask = (uint8_t)(r % 2u ? 15u : 1u + r % 15u),
                                               .alpha_test = 1,
                                               .alpha_translucent = 1};
            struct sgx535_fs_feedback f = {.depth_func = 7,
                                           .stencil_func = 7,
                                           .back_func = 7,
                                           .alpha_func = (uint8_t)func,
                                           .alpha_ref = (uint8_t)rnd(seed)};
            unsigned char sb[4] = {(unsigned char)rnd(seed), (unsigned char)rnd(seed),
                                   (unsigned char)rnd(seed),
                                   (unsigned char)(r < 4 ? f.alpha_ref : rnd(seed))};
            unsigned char db[4] = {(unsigned char)rnd(seed), (unsigned char)rnd(seed),
                                   (unsigned char)rnd(seed), (unsigned char)rnd(seed)};
            float src[4] = {sb[0] / 255.0f, sb[1] / 255.0f, sb[2] / 255.0f, sb[3] / 255.0f}, z;
            uint32_t fb[2], got, want = bgra(sb);
            const unsigned a = sb[3], ref = f.alpha_ref;
            const bool pass = func == 0   ? false
                              : func == 1 ? a < ref
                              : func == 2 ? a == ref
                              : func == 3 ? a <= ref
                              : func == 4 ? a > ref
                              : func == 5 ? a != ref
                              : func == 6 ? a >= ref
                                          : true;
            bool gone;
            sgx535_fs_feedback_words(&f, fb);
            CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.pass_type == 1 &&
                  !variant.phase2 && !variant.punchthrough && !variant.no_color);
            for (unsigned c = 0; c < 4; c++)
                if (!((unsigned)k.colormask >> c & 1u)) {
                    const uint32_t mask = 0xffu << (8u * (unsigned)"\2\1\0\3"[c]);
                    want = (want & ~mask) | (bgra(db) & mask);
                }
            CHECK(epilogue_run(src, bgra(db), 0, fb, 0, 0, &got, &gone, &z) && !gone &&
                  got == (pass ? want : bgra(db)));
            epilogue_cases++;
        }
    {
        struct sgx535_fs_epilogue_key k = {
            .target = SGX535_FS_TARGET_B8G8R8A8, .alpha_test = 1, .alpha_translucent = 1};
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.no_color &&
              !variant.instruction_count);
        k.colormask = 15, k.blend = 1;
        k.rgb_src = k.alpha_src = SGX535_FS_SRC_ALPHA;
        k.rgb_dst = k.alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA;
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.pass_type == 2 &&
              variant.punchthrough);
        k.blend = 0, k.logic = 1, k.logic_op = 6; /* XOR */
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.pass_type == 2);
        k.logic = 0, k.keep_tag = 1;
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.pass_type == 4);
    }
    for (unsigned form = 0; form < 2; form++) {
        struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                           .colormask = 15,
                                           .alpha_test = 1,
                                           .alpha_translucent = 1};
        epilogue_body(b, form == 0, form == 1);
        CHECK(sgx535_fs_compile(b->ir, b->n, key, &body) == SGX535_FS_OK);
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK &&
              variant.pass_type == (form ? 5 : 4) && variant.phase2);
    }
}

/* Colour suppression and visibility are independent: all three no-write
 * states preserve destination bytes while alpha/discard/depth still execute. */
static void no_colour_effects(struct builder *b, const struct sgx535_fs_key *key)
{
    for (unsigned effect = 0; effect < 4; effect++) {
        epilogue_body(b, effect == 2, effect == 3);
        CHECK(sgx535_fs_compile(b->ir, b->n, key, &body) == SGX535_FS_OK);
        for (unsigned mode = 0; mode < 3; mode++) {
            struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                               .colormask = mode ? 15 : 0,
                                               .alpha_test = effect == 1,
                                               .logic = mode == 1,
                                               .logic_op = 5,
                                               .blend = mode == 2,
                                               .rgb_src = SGX535_FS_ZERO,
                                               .rgb_dst = SGX535_FS_ONE,
                                               .alpha_src = SGX535_FS_ZERO,
                                               .alpha_dst = SGX535_FS_ONE};
            const enum sgx535_fs_status status = sgx535_fs_link(&body, &k, &variant);
            CHECK(status == SGX535_FS_OK && !variant.colormask);
            if (!effect) {
                CHECK(variant.no_color && !variant.instruction_count && !variant.phase2);
                continue;
            }
            CHECK(!variant.no_color && variant.instruction_count && variant.phase2 &&
                  !(variant.phase2 & 1u) && variant.punchthrough &&
                  variant.pass_type == (effect == 3 ? 5
                                        : mode      ? 2
                                                    : 4));
            for (unsigned sample = 0; sample < 2; sample++) {
                const float src[4] = {.125f, .5f, .875f, sample ? .75f : .25f};
                const struct sgx535_fs_feedback feedback = {.depth_func = 7,
                                                            .depth_write = 1,
                                                            .stencil_func = 7,
                                                            .alpha_func = effect == 1 ? 4 : 7,
                                                            .alpha_ref = 128};
                uint32_t fb[2], got = 0;
                bool discarded;
                float z;
                sgx535_fs_feedback_words(&feedback, fb);
                CHECK(epilogue_run(src, 0x7a352614u, 0, fb, (float)sample, sample ? .75f : .25f,
                                   &got, &discarded, &z));
                CHECK(got == 0x7a352614u &&
                      discarded == (effect == 1 ? !sample : effect == 2 && sample));
                if (effect == 3)
                    CHECK(z == (sample ? .75f : .25f));
            }
        }
    }
}

/* gl_FragDepth with every colour epilogue and with discard and alpha test, a blended
 * depth-writing draw included. Pass type 5, the depth from
 * depthf, the colour phase's blend or logic op over the target, and a pixel the discard or the
 * alpha test kills keeps the target and feeds back no depth. */
static void depth_with_epilogues(struct builder *b, const struct sgx535_fs_key *key)
{
    const uint32_t target = 0x80008000u;               /* B 0, G 128, R 0, A 128 */
    for (unsigned visible = 0; visible < 4; visible++) /* depth, + discard, + alpha, + both */
        for (unsigned mode = 0; mode < 4; mode++) {    /* store, blend, logic XOR, mask */
            struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                               .colormask = mode == 3 ? 5 : 15,
                                               .alpha_test = visible >= 2,
                                               .blend = mode == 1,
                                               .rgb_src = SGX535_FS_SRC_ALPHA,
                                               .rgb_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA,
                                               .alpha_src = SGX535_FS_SRC_ALPHA,
                                               .alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA,
                                               .logic = mode == 2,
                                               .logic_op = 6 /* XOR */};
            epilogue_body(b, visible & 1u, true);
            CHECK(sgx535_fs_compile(b->ir, b->n, key, &body) == SGX535_FS_OK);
            CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && !variant.reason &&
                  variant.pass_type == 5 && variant.phase2 && !(variant.phase2 & 1u) &&
                  variant.punchthrough);
            for (unsigned sample = 0; sample < 4; sample++) {
                /* sample 1 discards, sample 2 fails the alpha test (191 GREATER 255) */
                const float src[4] = {1.0f, 0.25f, 0.0f, .75f};
                const struct sgx535_fs_feedback feedback = {.depth_func = 7,
                                                            .depth_write = 1,
                                                            .stencil_func = 7,
                                                            .alpha_func = k.alpha_test ? 4 : 7,
                                                            .alpha_ref = sample == 2 ? 255 : 128};
                const bool killed =
                    (sample == 1 && (visible & 1u)) || (sample == 2 && k.alpha_test);
                uint32_t fb[2], got = 0, want;
                bool discarded;
                float z = -1.0f;
                sgx535_fs_feedback_words(&feedback, fb);
                CHECK(epilogue_run(src, target, 0, fb, sample == 1 ? 1.0f : 0.0f, .375f, &got,
                                   &discarded, &z));
                CHECK(discarded == killed);
                if (killed) {
                    CHECK(got == target);
                    continue;
                }
                CHECK(z == .375f);
                /* B8G8R8A8: src B 0, G 64, R 255, A 191; the blend 0.75 src + 0.25 dst
                 * (alpha too); the mask keeps G and A of the target (R and B written) */
                want = mode == 1   ? 0xafbf5000u
                       : mode == 2 ? 0xbfff4000u ^ target
                       : mode == 3 ? 0x80ff8000u
                                   : 0xbfff4000u;
                for (unsigned c = 0; c < 4; c++) {
                    const int have = (int)(got >> (8u * c) & 0xffu),
                              exp = (int)(want >> (8u * c) & 0xffu);
                    if (abs(have - exp) > 1) {
                        fprintf(stderr, "depth epilogue %u/%u sample %u: %08x, want %08x\n",
                                visible, mode, sample, got, want);
                        CHECK(0);
                        break;
                    }
                }
            }
        }
}

/* Pass type 4 hands the ISP the plane its pcoeff builds from ZABS (A, B, C at
 * PA ZABS..ZABS+2). The instruction names them by role, as EMGD's PCOEFF builder
 * does: src0 the PA before ZABS, src1 the PA after A (USE0 src0 20:14, src1 13:7,
 * src2 sa[feedback1]). A program that iterates nothing gets a POSITION issue
 * ahead of ZABS, so the PA before it exists. The model does not evaluate
 * pcoeff, so only the words say which registers it reads. */
static void pcoeff_roles(struct builder *b, const struct sgx535_fs_key *key)
{
    const struct sgx535_fs_key two = {.varying = {{SGX535_FS_SMOOTH, 2, 0}}};
    for (unsigned form = 0; form < 4; form++) {
        /* an alpha test and a discard without PA input; a discard reading
         * gl_FragCoord; a discard reading a two-component varying */
        const uint32_t zabs = form == 3 ? 2u : 4u, iterated = form == 3 ? 2u : form == 2 ? 4u : 0u;
        struct sgx535_fs_epilogue_key k = {
            .target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15, .alpha_test = form == 0};
        uint32_t f1 = 0, pcoeff = zabs == 2 ? 0xb0004180u : 0xb000c280u;
        const struct sgx535_fs_iteration *z;
        if (form >= 2) {
            b->n = 0;
            add(b, form == 2 ? I(.op = SGX535_FS_SYSTEM, .index = SGX535_FS_FRAG_X)
                             : I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
            for (unsigned c = 1; c < 4; c++)
                add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)c));
            add(b,
                I(.op = SGX535_FS_KILL, .src = {add(b, I(.op = SGX535_FS_UNIFORM, .index = 4))}));
            outputs(b, 0, 1, 2, 3);
        } else
            epilogue_body(b, form == 1, false);
        CHECK(sgx535_fs_compile(b->ir, b->n, form == 3 ? &two : key, &body) == SGX535_FS_OK);
        CHECK(body.iteration_count == (iterated ? 1u : 0u) && body.primary == iterated);
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.pass_type == 4);
        for (uint32_t c = 1; c < variant.constant_count; c++)
            if (variant.constant[c].kind == SGX535_FS_CONSTANT_EPILOGUE &&
                variant.constant[c].value == SGX535_FS_FEEDBACK1)
                f1 = c;
        CHECK(f1 && variant.words[0] == (pcoeff | f1) && variant.words[1] == 0xf8300004u);
        CHECK(variant.iteration_count == 2 && variant.primary == zabs + 4u);
        z = &variant.iteration[variant.iteration_count - 1u];
        CHECK(z->pa == zabs && z->dwords == 3 && !z->texture && z->douti == 0x0d80e00fu);
        /* the issue before ZABS: the body's own, or the POSITION that stands in */
        CHECK(variant.iteration[0].pa == 0 &&
              variant.iteration[0].dwords == (iterated ? iterated : 4u));
        if (form != 3)
            CHECK(variant.iteration[0].douti == 0x0dc0d00fu);
    }
}

/* An odd primary count: the direct texture reads follow one another a dword
 * each, so one read leaves ZABS at pa1 directly after the colour in pa0, and a
 * four-dword varying with one read leaves it at pa5. EMGD's fixed-function
 * alpha test (`pcoeff pa0, pa2, sa1` over a one-dword colour) names the same
 * roles: src0 = pa[ZABS - 1], src1 = pa[ZABS + 1]. Words by hand from
 * use_encode.c's vistest(): word 0 = src0 << 14 | src1 << 7 | sa f1 over
 * 0xb0000000 (src1 bank PA, src2 bank SA), word 1 0xf8300004. */
static void pcoeff_after_texture(struct builder *b)
{
    const struct sgx535_fs_key narrow = {.varying = {{SGX535_FS_SMOOTH, 2, 0}}};
    const struct sgx535_fs_key wide = {.varying = {{SGX535_FS_SMOOTH, 4, 0}}};
    for (unsigned form = 0; form < 4; form++) {
        /* bit 0: a discard on the texel's alpha, else an alpha test; bit 1: a
         * four-dword varying read besides the texture */
        const bool discard = form & 1u, four = form & 2u;
        const uint32_t zabs = four ? 5u : 1u;
        struct sgx535_fs_epilogue_key k = {
            .target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15, .alpha_test = !discard};
        uint32_t f1 = 0, pcoeff = four ? 0xb0010300u : 0xb0000100u;
        uint16_t x, y, t, c[4];
        const struct sgx535_fs_iteration *z, *tex;
        b->n = 0;
        x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
        y = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1));
        t = add(b, I(.op = SGX535_FS_TEX, .index = 0, .dim = 2, .src = {x, y}));
        for (unsigned n = 0; n < 4; n++)
            c[n] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)n, .src = {t}));
        if (four) {
            c[0] = op2(b, SGX535_FS_MUL, x, c[0]);
            c[1] = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 2));
            c[2] = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 3));
        }
        if (discard)
            add(b, I(.op = SGX535_FS_KILL, .src = {op2(b, SGX535_FS_SLT, c[3], constf(b, 0.5f))}));
        outputs(b, c[0], c[1], c[2], c[3]);
        CHECK(sgx535_fs_compile(b->ir, b->n, four ? &wide : &narrow, &body) == SGX535_FS_OK);
        /* the discard is the predicate form (p1 holds the pass) of a GLSL
         * `if (t.a < 0.5) discard;` */
        CHECK(!discard || body.kill_pred);
        CHECK(body.iteration_count == (four ? 2u : 1u) && body.primary == zabs);
        tex = &body.iteration[body.iteration_count - 1u];
        CHECK(tex->texture && tex->dwords == 1 && tex->pa == zabs - 1u);
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.pass_type == 4);
        for (uint32_t n = 1; n < variant.constant_count; n++)
            if (variant.constant[n].kind == SGX535_FS_CONSTANT_EPILOGUE &&
                variant.constant[n].value == SGX535_FS_FEEDBACK1)
                f1 = n;
        CHECK(f1 && variant.words[0] == (pcoeff | f1) && variant.words[1] == 0xf8300004u);
        CHECK(variant.iteration_count == body.iteration_count + 1u && variant.primary == zabs + 4u);
        z = &variant.iteration[variant.iteration_count - 1u];
        CHECK(z->pa == zabs && z->dwords == 3 && !z->texture && z->douti == 0x0d80e00fu);
        /* the texture's own issue is unchanged, directly before ZABS */
        tex = &variant.iteration[variant.iteration_count - 2u];
        CHECK(tex->texture && tex->dwords == 1 && tex->pa == zabs - 1u);
    }
}

/* The linked program of IR's sole discard on IN: each pixel's discard into GONE; the body's
 * tests that write p1, float (FSUB) or bitwise, into TESTS[0] and TESTS[1]. */
static bool discards(const struct sgx535_fs_instruction *ir, uint32_t n,
                     const struct sgx535_fs_key *key, const struct inputs *in, bool gone[4],
                     unsigned tests[2])
{
    static const struct sgx535_fs_epilogue_key opaque = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                         .colormask = 15};
    struct sgx535_sim sim;
    texture_key = key;
    if (sgx535_fs_compile(ir, n, key, &body) != SGX535_FS_OK ||
        sgx535_fs_link(&body, &opaque, &variant) != SGX535_FS_OK || !variant.phase2)
        return false;
    tests[0] = tests[1] = 0;
    for (uint32_t i = 0; i < body.instruction_count; i++) {
        const uint32_t w0 = body.words[2 * i], w1 = body.words[2 * i + 1];
        if (w1 >> 27 == 9 && (w1 >> 2 & 3u) == 1)
            tests[(w0 >> 18 & 3u) == 3 ? 1 : 0]++;
    }
    load(&sim, key, in);
    if (!sgx535_sim_run(&sim, variant.words, variant.phase2) ||
        !sgx535_sim_run(&sim, variant.words + 2u * variant.phase2,
                        variant.instruction_count - variant.phase2))
        return false;
    for (unsigned p = 0; p < 4; p++)
        gone[p] = sim.pixel[p].discarded;
    return true;
}

/* A sole discard of SLT or SGE (p1 the pass, EMGD's form) kills exactly where the regular
 * compare holds: a - b < 0 or a - b >= 0, false for an unordered difference (a NaN operand, inf
 * - inf), so a NaN never kills. Uniform operands carry the words: NaNs of both signs and a
 * payload, infinities, signed zeros and finite values, against each other and against
 * constants (a - b in fmad, then a bitwise test of its word); a texel of bytes against a
 * constant keeps one float test. Each agrees with the same compare used twice (the kill flag). */
static void discard_unordered(struct builder *b)
{
    static const uint32_t word[] = {0x7fc00000u, 0xffc00000u, 0x7f800001u, 0x7f800000u,
                                    0xff800000u, 0x00000000u, 0x80000000u, 0x3f800000u,
                                    0xbf800000u, 0x3e800000u, 0x3f000000u};
    const unsigned words = sizeof(word) / sizeof(word[0]);
    const struct sgx535_fs_key narrow = {.varying = {{SGX535_FS_SMOOTH, 2, 0}}}, none = {0};
    unsigned cases = 0, nan_kept = 0;
    for (unsigned op = SGX535_FS_SLT; op <= SGX535_FS_SGE; op++)
        for (unsigned form = 0; form < 4; form++)
            for (unsigned i = 0; i < (form == 3 ? 8u : words); i++)
                for (unsigned j = 0; j < (form ? 1u : words); j++) {
                    struct sgx535_fs_instruction ir[2][24];
                    uint32_t n[2] = {0, 0};
                    struct inputs in;
                    bool gone[2][4], pred[2];
                    unsigned tests[2][2];
                    memset(&in, 0, sizeof(in));
                    in.uniform[0] = word[i];
                    in.uniform[1] = word[j];
                    for (unsigned p = 0; p < 4; p++)
                        for (unsigned c = 0; c < 2; c++)
                            in.varying[p][0][c] = (float)((i * 4u + p * 3u + c * 7u) % 16u) / 16.0f;
                    for (unsigned twice = 0; twice < 2; twice++) {
                        uint16_t x, y, c;
                        b->n = 0;
                        if (form == 3) {
                            uint16_t u = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
                            uint16_t v = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1));
                            uint16_t t =
                                add(b, I(.op = SGX535_FS_TEX, .index = 0, .dim = 2, .src = {u, v}));
                            x = add(b, I(.op = SGX535_FS_TEXC, .comp = 3, .src = {t}));
                            y = constf(b, 0.5f);
                        } else {
                            x = add(b, I(.op = SGX535_FS_UNIFORM, .index = 0));
                            y = form == 0 ? add(b, I(.op = SGX535_FS_UNIFORM, .index = 1))
                                          : constf(b, 0.25f);
                            if (form == 2) {
                                const uint16_t swap = x;
                                x = y, y = swap;
                            }
                        }
                        c = op2(b, (uint8_t)op, x, y);
                        add(b, I(.op = SGX535_FS_KILL, .src = {c}));
                        uint16_t half = constf(b, 0.5f);
                        outputs(b, twice ? c : half, half, half, half);
                        memcpy(ir[twice], b->ir, b->n * sizeof(b->ir[0]));
                        n[twice] = b->n;
                        CHECK(discards(ir[twice], n[twice], form == 3 ? &narrow : &none, &in,
                                       gone[twice], tests[twice]));
                        pred[twice] = body.kill_pred;
                    }
                    /* the predicate form: one float test where both operands are finite; else
                     * SLT's float test of max(b - a, 0) and SGE's bitwise test of b - a; the
                     * kill flag's compare otherwise */
                    const unsigned bitwise = form != 3 && op == SGX535_FS_SGE;
                    CHECK(pred[0] && !pred[1]);
                    CHECK(tests[0][bitwise] == 1 && tests[0][!bitwise] == 0);
                    for (unsigned p = 0; p < 4; p++) {
                        CHECK(gone[0][p] == gone[1][p]);
                        if (form != 3) {
                            const float a = f32(form == 2 ? 0x3e800000u : word[i]),
                                        bb = f32(form == 0   ? word[j]
                                                 : form == 1 ? 0x3e800000u
                                                             : word[i]);
                            const float d = a - bb;
                            CHECK(gone[0][p] == (op == SGX535_FS_SLT ? d < 0.0f : d >= 0.0f));
                            nan_kept += d != d && !gone[0][p];
                        }
                    }
                    cases++;
                }
    CHECK(cases == 2u * (words * words + 2u * words + 8u) && nan_kept > 0);
}

static void epilogue_tests(unsigned *seed)
{
    static const uint8_t factors[] = {SGX535_FS_ZERO,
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
                                      SGX535_FS_SRC_ALPHA_SATURATE};
    struct sgx535_fs_key key = key4();
    struct builder *b = calloc(1, sizeof(*b));
    const uint32_t nofeedback[2] = {0, 0};
    unsigned refused = 0;
    epilogue_body(b, false, false);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    /* Blending: every factor pair with every equation, colour and alpha alike,
     * and a sample of separate alpha halves; GL within 1/255. */
    for (unsigned e = 0; e < 5; e++)
        for (unsigned i = 0; i < sizeof(factors); i++)
            for (unsigned j = 0; j < sizeof(factors); j++)
                for (unsigned sep = 0; sep < 2; sep++) {
                    struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                       .colormask = 15,
                                                       .blend = 1,
                                                       .rgb_src = factors[i],
                                                       .rgb_dst = factors[j],
                                                       .rgb_eq = (uint8_t)e};
                    unsigned ea = sep ? (unsigned)rnd(seed) % 5u : e;
                    k.alpha_src = sep ? factors[(unsigned)rnd(seed) % sizeof(factors)] : factors[i];
                    k.alpha_dst = sep ? factors[(unsigned)rnd(seed) % sizeof(factors)] : factors[j];
                    k.alpha_eq = (uint8_t)ea;
                    if (sgx535_fs_link(&body, &k, &variant) != SGX535_FS_OK) {
                        /* only GL's invalid states: SRC_ALPHA_SATURATE as a destination */
                        CHECK(k.rgb_dst == SGX535_FS_SRC_ALPHA_SATURATE ||
                              k.alpha_dst == SGX535_FS_SRC_ALPHA_SATURATE);
                        refused++;
                        continue;
                    }
                    /* the body iterates nothing; a translucent epilogue's pa0
                     * must be the task's */
                    CHECK(body.primary == 0 && (variant.pass_type != 1 || variant.primary >= 1));
                    epilogue_variants++;
                    for (unsigned r = 0; r < 8; r++) {
                        unsigned char sb[4], db[4], kb[4];
                        double s[4], d[4], kk[4];
                        float src[4];
                        uint32_t got;
                        bool gone;
                        float z;
                        for (unsigned c = 0; c < 4; c++) {
                            sb[c] = (unsigned char)rnd(seed), db[c] = (unsigned char)rnd(seed);
                            kb[c] = (unsigned char)rnd(seed);
                            src[c] = (float)sb[c] / 255.0f;
                            s[c] = sb[c] / 255.0, d[c] = db[c] / 255.0, kk[c] = kb[c] / 255.0;
                        }
                        if (variant.no_color) {
                            CHECK(k.rgb_src == SGX535_FS_ZERO && k.rgb_dst == SGX535_FS_ONE);
                            continue;
                        }
                        if (!epilogue_run(src, bgra(db), bgra(kb), nofeedback, 0, 0, &got, &gone,
                                          &z)) {
                            CHECK(0);
                            break;
                        }
                        for (unsigned c = 0; c < 4; c++) {
                            unsigned eq = c == 3 ? k.alpha_eq : k.rgb_eq;
                            uint8_t fs = c == 3 ? k.alpha_src : k.rgb_src;
                            uint8_t fd = c == 3 ? k.alpha_dst : k.rgb_dst;
                            double x = gl_factor(fs, c, s, d, kk) * s[c],
                                   y = gl_factor(fd, c, s, d, kk) * d[c], v;
                            v = eq == SGX535_FS_EQ_ADD                ? x + y
                                : eq == SGX535_FS_EQ_SUBTRACT         ? x - y
                                : eq == SGX535_FS_EQ_REVERSE_SUBTRACT ? y - x
                                : eq == SGX535_FS_EQ_MIN              ? fmin(s[c], d[c])
                                                                      : fmax(s[c], d[c]);
                            v = v < 0 ? 0 : v > 1 ? 1 : v;
                            {
                                int want = (int)lrint(v * 255),
                                    have = (int)(got >> (8u * (unsigned)"\2\1\0\3"[c]) & 0xffu);
                                epilogue_cases++;
                                if (abs(want - have) > 1) {
                                    fprintf(
                                        stderr,
                                        "blend %u/%u eq %u (alpha %u/%u eq %u) c%u: %d, GL %d\n",
                                        k.rgb_src, k.rgb_dst, k.rgb_eq, k.alpha_src, k.alpha_dst,
                                        k.alpha_eq, c, have, want);
                                    CHECK(0);
                                }
                            }
                        }
                    }
                }
    printf("epilogue: %u blend variants, %u refused (GL-invalid), ", epilogue_variants, refused);
    /* Colour masks and logic ops: exact bytes. */
    for (unsigned mask = 0; mask < 16; mask++)
        for (unsigned op = 0; op < 17; op++) {
            struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                               .colormask = (uint8_t)mask,
                                               .logic = op < 16,
                                               .logic_op = (uint8_t)(op & 15u)};
            unsigned char sb[4], db[4];
            float src[4];
            uint32_t got, s32, d32, want;
            bool gone;
            float z;
            CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK);
            /* a partial mask or a logic op goes through pa0 */
            CHECK(variant.no_color || (mask == 15 && (op == 16 || op == 3)) ||
                  variant.primary >= 1);
            for (unsigned c = 0; c < 4; c++) {
                sb[c] = (unsigned char)rnd(seed), db[c] = (unsigned char)rnd(seed);
                src[c] = (float)sb[c] / 255.0f;
            }
            s32 = bgra(sb), d32 = bgra(db);
            switch (op) {
            case 0:
                want = 0;
                break;
            case 1:
                want = s32 & d32;
                break;
            case 2:
                want = s32 & ~d32;
                break;
            case 4:
                want = ~s32 & d32;
                break;
            case 5:
                want = d32;
                break;
            case 6:
                want = s32 ^ d32;
                break;
            case 7:
                want = s32 | d32;
                break;
            case 8:
                want = ~(s32 | d32);
                break;
            case 9:
                want = ~(s32 ^ d32);
                break;
            case 10:
                want = ~d32;
                break;
            case 11:
                want = s32 | ~d32;
                break;
            case 12:
                want = ~s32;
                break;
            case 13:
                want = ~s32 | d32;
                break;
            case 14:
                want = ~(s32 & d32);
                break;
            case 15:
                want = ~0u;
                break;
            default:
                want = s32;
                break; /* COPY, and no logic op */
            }
            {
                /* the mask keeps the target's bytes: R 2, G 1, B 0, A 3 */
                uint32_t keep = 0;
                for (unsigned c = 0; c < 4; c++)
                    if (!(mask >> c & 1u))
                        keep |= 0xffu << (8u * (unsigned)"\2\1\0\3"[c]);
                want = (want & ~keep) | (d32 & keep);
            }
            if (variant.no_color) {
                CHECK(want == d32);
                continue;
            }
            if (!epilogue_run(src, d32, 0, nofeedback, 0, 0, &got, &gone, &z))
                CHECK(0);
            else if (got != want) {
                fprintf(stderr, "mask %x logic %u: %08x, GL %08x\n", mask, op, got, want);
                CHECK(0);
            }
            epilogue_cases++;
        }
    /* Alpha test (8 functions), discard, depth output. */
    for (unsigned func = 0; func < 8; func++)
        for (unsigned r = 0; r < 16; r++) {
            struct sgx535_fs_epilogue_key k = {
                .target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15, .alpha_test = 1};
            struct sgx535_fs_feedback f = {.depth_func = 1,
                                           .stencil_func = 7,
                                           .alpha_func = (uint8_t)func,
                                           .alpha_ref = (uint8_t)rnd(seed)};
            uint32_t fb[2], got;
            unsigned char sb[4] = {10, 20, 30, (unsigned char)(r < 2 ? f.alpha_ref : rnd(seed))};
            float src[4] = {10 / 255.0f, 20 / 255.0f, 30 / 255.0f, (float)sb[3] / 255.0f}, z;
            bool gone, pass;
            unsigned a = sb[3], ref = f.alpha_ref;
            sgx535_fs_feedback_words(&f, fb);
            CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.pass_type == 4);
            pass = func == 0   ? false
                   : func == 1 ? a < ref
                   : func == 2 ? a == ref
                   : func == 3 ? a <= ref
                   : func == 4 ? a > ref
                   : func == 5 ? a != ref
                   : func == 6 ? a >= ref
                               : true;
            if (!epilogue_run(src, 0, 0, fb, 0, 0, &got, &gone, &z))
                CHECK(0);
            else
                CHECK(gone == !pass && (!pass || got == bgra(sb)));
            epilogue_cases++;
        }
    /* The alpha test with blending, masks and logic ops (pass type 2): where
     * the pixel passes, phase 2 writes what the one-phase variant writes. */
    for (unsigned i = 0; i < 400; i++) {
        const uint32_t always[2] = {0x0000e001u, 0x0000ee00u}; /* stencil and alpha ALWAYS */
        struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                           .colormask = (uint8_t)(1u + (unsigned)rnd(seed) % 15u)};
        unsigned char sb[4], db[4], kb[4];
        float src[4], z;
        uint32_t one, two;
        bool gone, opaque;
        if (i % 3u == 0) {
            k.logic = 1, k.logic_op = (uint8_t)((unsigned)rnd(seed) % 16u);
        } else if (i % 3u == 1) {
            k.blend = 1;
            k.rgb_src = k.alpha_src = factors[(unsigned)rnd(seed) % (sizeof(factors) - 1u)];
            k.rgb_dst = k.alpha_dst = factors[(unsigned)rnd(seed) % (sizeof(factors) - 1u)];
            k.rgb_eq = k.alpha_eq = (uint8_t)((unsigned)rnd(seed) % 5u);
        }
        for (unsigned c = 0; c < 4; c++) {
            sb[c] = (unsigned char)rnd(seed), db[c] = (unsigned char)rnd(seed);
            kb[c] = (unsigned char)rnd(seed);
            src[c] = (float)sb[c] / 255.0f;
        }
        if (sgx535_fs_link(&body, &k, &variant) != SGX535_FS_OK || variant.no_color)
            continue;
        CHECK(epilogue_run(src, bgra(db), bgra(kb), nofeedback, 0, 0, &one, &gone, &z));
        opaque = (!k.logic || k.logic_op == 3) &&
                 (!k.blend || (k.rgb_src == SGX535_FS_ONE && k.rgb_dst == SGX535_FS_ZERO &&
                               k.rgb_eq == SGX535_FS_EQ_ADD));
        k.alpha_test = 1;
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.phase2 % 2u == 0 &&
              variant.punchthrough && variant.pass_type == (opaque ? 4 : 2));
        CHECK(epilogue_run(src, bgra(db), bgra(kb), always, 0, 0, &two, &gone, &z) && !gone &&
              one == two);
        epilogue_cases++;
        epilogue_punchthrough++;
    }
    epilogue_body(b, true, false);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    for (unsigned kill = 0; kill < 2; kill++) {
        struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15};
        const uint32_t fb[2] = {0x0000e001u, 0x0000ee00u}; /* stencil and alpha ALWAYS */
        float src[4] = {0.5f, 0.25f, 0.75f, 1.0f}, z;
        uint32_t got;
        bool gone;
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.pass_type == 4);
        CHECK(epilogue_run(src, 0, 0, fb, kill ? 1.0f : 0.0f, 0, &got, &gone, &z) &&
              gone == (kill != 0));
        epilogue_cases++;
    }
    epilogue_body(b, false, true);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    {
        struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15};
        const uint32_t fb[2] = {0x0000e001u, 0x0000ee00u};
        float src[4] = {0.5f, 0.25f, 0.75f, 1.0f}, z = 0;
        uint32_t got;
        bool gone;
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.pass_type == 5);
        CHECK(epilogue_run(src, 0, 0, fb, 0, 0.625f, &got, &gone, &z) && z == 0.625f);
        epilogue_cases++;
    }
    pcoeff_roles(b, &key);
    pcoeff_after_texture(b);
    discard_unordered(b);
    printf("%u cases (%u with a colour phase after the alpha test)\n", epilogue_cases,
           epilogue_punchthrough);
    no_colour_effects(b, &key);
    depth_with_epilogues(b, &key);
    alpha_translucent_links(b, &key);
    free(b);
}

/* The o0 bytes of pixel 0 after V runs on a quad whose target holds TARGET. */
static uint32_t run_over_target(const struct sgx535_fs_variant *v, uint32_t target)
{
    static const float src[4] = {.125f, .5f, .875f, .25f};
    struct sgx535_sim sim;
    memset(&sim, 0, sizeof(sim));
    for (uint32_t c = 1; c < v->constant_count; c++) {
        const struct sgx535_fs_constant *k = &v->constant[c];
        CHECK(k->kind == SGX535_FS_CONSTANT_UNIFORM && k->value < 4);
        sim.sa[c] = sgx535_sim_bits(src[k->value & 3u]);
    }
    for (unsigned p = 0; p < 4; p++)
        sim.pixel[p].o[0] = target;
    CHECK(sgx535_sim_run(&sim, v->words, v->instruction_count));
    for (unsigned p = 1; p < 4; p++)
        CHECK(sim.pixel[p].o[0] == sim.pixel[0].o[0]);
    return sim.pixel[0].o[0];
}

/* An occlusion query counts an object that keeps its tag, and ISPA's NO_TAG_WRITE (the omitted
 * task) does not. keep_tag on a key that writes no colour (a zero mask, logic NOOP, blend ZERO and
 * ONE) and has no visibility effect links to the masked write of mask 0: an opaque pass (type 0)
 * with its tag kept, the colour pack of a partial mask and `sop2wm.end o0.bytemask0000, pa0,
 * pa0`, the colormask 0 (UPASSCTL 0); the target's bytes stay (the device evidence for pass type 0
 * is in docs/internals/compiler/index.md, fragment backend). With keep_tag clear, and for a key that writes colour
 * or has a visibility effect, the link does not change. */
static void keep_tag_masked_write(void)
{
    static struct sgx535_fs_variant plain, reference;
    static const struct sgx535_fs_epilogue_key mask7 = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                        .colormask = 7};
    enum { NOOP_OP = 5, COPY_OP = 3 };
    struct {
        const char *name;
        struct sgx535_fs_epilogue_key k;
        bool quiet;
    } forms[] = {
        {"mask 0", {.target = SGX535_FS_TARGET_B8G8R8A8}, true},
        {"mask 0, blend",
         {.target = SGX535_FS_TARGET_B8G8R8A8,
          .blend = 1,
          .rgb_src = SGX535_FS_SRC_ALPHA,
          .rgb_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA,
          .alpha_src = SGX535_FS_ONE,
          .alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA},
         true},
        {"mask 0, RGB8", {.target = SGX535_FS_TARGET_RGB8}, true},
        {"logic NOOP",
         {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15, .logic = 1, .logic_op = NOOP_OP},
         true},
        {"blend ZERO, ONE",
         {.target = SGX535_FS_TARGET_B8G8R8A8,
          .colormask = 15,
          .blend = 1,
          .rgb_src = SGX535_FS_ZERO,
          .rgb_dst = SGX535_FS_ONE,
          .alpha_src = SGX535_FS_ZERO,
          .alpha_dst = SGX535_FS_ONE},
         true},
        {"blend ZERO, ONE, subtract",
         {.target = SGX535_FS_TARGET_B8G8R8A8,
          .colormask = 15,
          .blend = 1,
          .rgb_src = SGX535_FS_ZERO,
          .rgb_dst = SGX535_FS_ONE,
          .alpha_src = SGX535_FS_ZERO,
          .alpha_dst = SGX535_FS_ONE,
          .rgb_eq = SGX535_FS_EQ_SUBTRACT},
         false},
        {"logic COPY",
         {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15, .logic = 1, .logic_op = COPY_OP},
         false},
        {"mask 15", {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15}, false},
        {"mask 7", {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 7}, false},
        {"mask 8", {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 8}, false},
        {"blend",
         {.target = SGX535_FS_TARGET_B8G8R8A8,
          .colormask = 15,
          .blend = 1,
          .rgb_src = SGX535_FS_SRC_ALPHA,
          .rgb_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA,
          .alpha_src = SGX535_FS_ONE,
          .alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA},
         false},
    };
    struct sgx535_fs_key key = key4();
    struct builder *b = calloc(1, sizeof(*b));
    const uint32_t target = 0x7a352614u;
    CHECK(b != NULL);
    if (!b)
        return;
    epilogue_body(b, false, false);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    CHECK(sgx535_fs_link(&body, &mask7, &reference) == SGX535_FS_OK && !reference.no_color &&
          reference.pass_type == 0 && reference.colormask == 7 && !reference.phase2 &&
          reference.instruction_count >= body.instruction_count + 3u);
    CHECK(run_over_target(&reference, target) != target);
    for (unsigned i = 0; i < sizeof(forms) / sizeof(forms[0]); i++) {
        struct sgx535_fs_epilogue_key k = forms[i].k;
        const uint32_t last = 2u * (reference.instruction_count - 1u);
        char text[160];
        CHECK(sgx535_fs_epilogue_no_color(&k) == forms[i].quiet);
        /* keep_tag clear: the link as it was; a quiet key omits the task */
        k.keep_tag = 0;
        CHECK(sgx535_fs_link(&body, &k, &plain) == SGX535_FS_OK);
        if (forms[i].quiet) {
            CHECK(plain.no_color && !plain.instruction_count && !plain.colormask &&
                  !plain.pass_type && !plain.phase2 && !plain.punchthrough);
            CHECK(plain.constant_count == body.constant_count &&
                  plain.iteration_count == body.iteration_count);
        } else
            CHECK(!plain.no_color && plain.instruction_count);
        k.keep_tag = 1;
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK);
        if (!forms[i].quiet) {
            /* a key that writes colour ignores the bit */
            CHECK(!memcmp(&variant, &plain, sizeof(variant)));
            continue;
        }
        CHECK(!variant.no_color && !variant.colormask && variant.pass_type == 0 &&
              !variant.phase2 && !variant.punchthrough && !variant.per_instance);
        CHECK(variant.constant_count == body.constant_count &&
              variant.iteration_count == body.iteration_count);
        /* the colour pack and the mask 7 write, but for the write's mask */
        CHECK(variant.instruction_count == reference.instruction_count);
        CHECK(!memcmp(variant.words, reference.words, last * sizeof(uint32_t)));
        CHECK(variant.words[last] != reference.words[last] ||
              variant.words[last + 1] != reference.words[last + 1]);
        CHECK(sgx535_sim_text(variant.words[last], variant.words[last + 1], text, sizeof(text)) &&
              strstr(text, "sop2wm") && strstr(text, ".end") &&
              strstr(text, "o0.bytemask0000, pa0, pa0,"));
        if (!(strstr(text, "o0.bytemask0000, pa0, pa0,") && strstr(text, ".end")))
            fprintf(stderr, "keep_tag %s: %s\n", forms[i].name, text);
        /* nothing is written: the target stays whole */
        CHECK(run_over_target(&variant, target) == target);
    }
    /* the bit is 0 or 1 */
    if (POULSBACK_SELFCHECK) {
        struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8, .keep_tag = 2};
        epilogue_body(b, false, false);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_ERR_ARGUMENT);
    }
    /* a visibility effect keeps its program, with the bit or not */
    for (unsigned effect = 1; effect < 4; effect++) {
        struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                           .alpha_test = effect == 1};
        epilogue_body(b, effect == 2, effect == 3);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        CHECK(sgx535_fs_link(&body, &k, &plain) == SGX535_FS_OK && !plain.no_color);
        k.keep_tag = 1;
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK);
        CHECK(!memcmp(&variant, &plain, sizeof(variant)));
    }
    free(b);
}

/* ---- the ISP's stencil-update erratum: the stencil punch-through variant ---- */

/* A hash of what a link gave, FNV-1a over its status and, when it linked, every field a draw
 * reads: words, SA table, iterations and the pass fields. */
static uint32_t link_hash(enum sgx535_fs_status status, const struct sgx535_fs_variant *v)
{
    uint32_t hash = 2166136261u;
#define MIX(x) hash = (hash ^ (uint32_t)(x)) * 16777619u
    MIX(status);
    if (status != SGX535_FS_OK)
        return hash;
    MIX(v->instruction_count), MIX(v->temps), MIX(v->primary), MIX(v->phase2);
    MIX(v->pass_type), MIX(v->punchthrough), MIX(v->colormask), MIX(v->no_color);
    MIX(v->per_instance), MIX(v->constant_count), MIX(v->iteration_count);
    for (uint32_t w = 0; w < 2u * v->instruction_count; w++)
        MIX(v->words[w]);
    for (uint32_t c = 0; c < v->constant_count; c++)
        MIX(v->constant[c].kind), MIX(v->constant[c].value);
    for (uint32_t i = 0; i < v->iteration_count; i++)
        MIX(v->iteration[i].douti), MIX(v->iteration[i].pa), MIX(v->iteration[i].dwords);
#undef MIX
    return hash;
}

/* A key without the erratum's bit links to pinned words: every
 * combination of a plain, discarding, depth-writing and both body, three colour masks, no
 * blend, source-alpha blend, blend ZERO and ONE, logic XOR and NOOP, alpha test and keep_tag,
 * as one FNV-1a over the links. A deliberate change to the epilogue's words updates the hash
 * (the depth-writing bodies link with blending, logic ops and the alpha test). */
static void fs_stencil_pt_off(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    static const uint8_t masks[3] = {0, 5, 15};
    uint32_t all = 2166136261u;
    unsigned links = 0;
    CHECK(b != NULL);
    for (unsigned form = 0; b && form < 4; form++) {
        epilogue_body(b, form & 1u, form & 2u);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        for (unsigned m = 0; m < 3; m++)
            for (unsigned mode = 0; mode < 5; mode++)
                for (unsigned alpha = 0; alpha < 2; alpha++)
                    for (unsigned tag = 0; tag < 2; tag++) {
                        struct sgx535_fs_epilogue_key k = {
                            .target = SGX535_FS_TARGET_B8G8R8A8,
                            .colormask = masks[m],
                            .blend = mode == 1 || mode == 2,
                            .rgb_src = mode == 1 ? SGX535_FS_SRC_ALPHA : SGX535_FS_ZERO,
                            .rgb_dst = mode == 1 ? SGX535_FS_ONE_MINUS_SRC_ALPHA : SGX535_FS_ONE,
                            .alpha_src = mode == 1 ? SGX535_FS_SRC_ALPHA : SGX535_FS_ZERO,
                            .alpha_dst = mode == 1 ? SGX535_FS_ONE_MINUS_SRC_ALPHA : SGX535_FS_ONE,
                            .logic = mode >= 3,
                            .logic_op = mode == 3 ? 6 : 5,
                            .alpha_test = (uint8_t)alpha,
                            .keep_tag = (uint8_t)tag};
                        const enum sgx535_fs_status status = sgx535_fs_link(&body, &k, &variant);
                        all = (all ^ link_hash(status, &variant)) * 16777619u;
                        links++;
                    }
    }
    CHECK(links == 240 && all == 0x561dffa0u);
    if (all != 0x561dffa0u)
        fprintf(stderr, "bit-off links: %u links, hash 0x%08x\n", links, all);
    free(b);
}

/* The SA index of epilogue word WHAT in V, 0 when V has none. */
static uint32_t epilogue_word(const struct sgx535_fs_variant *v, uint32_t what)
{
    for (uint32_t c = 1; c < v->constant_count; c++)
        if (v->constant[c].kind == SGX535_FS_CONSTANT_EPILOGUE && v->constant[c].value == what)
            return c;
    return 0;
}

/* Whether instruction AT of V is INSTR. */
static bool instruction_is(const struct sgx535_fs_variant *v, uint32_t at,
                           const struct sgx535_use_instruction *instr)
{
    uint32_t want[2];
    return at < v->instruction_count && sgx535_use_encode(instr, want) == SGX535_USE_OK &&
           v->words[2u * at] == want[0] && v->words[2u * at + 1u] == want[1];
}

/* `atst8 pa0, pa0, S1, S2` under the short predicate PRED, with the two-sided option TWOSIDED. */
static struct sgx535_use_instruction atst8_over(uint8_t pred, uint8_t end, uint8_t twosided,
                                                struct sgx535_use_operand s1,
                                                struct sgx535_use_operand s2)
{
    const struct sgx535_use_operand pa0 = {SGX535_USE_PA, 0, 0};
    return (struct sgx535_use_instruction){.opcode = SGX535_USE_ATST8,
                                           .pred = pred,
                                           .end = end,
                                           .twosided = twosided,
                                           .dst = pa0,
                                           .src = {pa0, s1, s2}};
}
static struct sgx535_use_operand sa_word(uint32_t number)
{
    return (struct sgx535_use_operand){SGX535_USE_SA, (uint8_t)number, 0};
}
/* The index of V's atst8 (or nop.end) that ends phase 1: the instruction before phase 2 or, when
 * a nop aligns phase 2, before that. */
static uint32_t phase1_end(const struct sgx535_fs_variant *v)
{
    const struct sgx535_use_instruction nop = {.opcode = SGX535_USE_NOP};
    return v->phase2 - (instruction_is(v, v->phase2 - 1u, &nop) ? 2u : 1u);
}
/* Whether V's last instruction of phase 1 is `atst8.end pa0, pa0, sa F0, sa F1` with the
 * two-sided option, no predicate (no discard). */
static bool stencil_pt_atst8(const struct sgx535_fs_variant *v, uint32_t f0, uint32_t f1)
{
    const struct sgx535_use_instruction atst8 = atst8_over(0, 1, 1, sa_word(f0), sa_word(f1));
    return instruction_is(v, phase1_end(v), &atst8);
}

/* V, linked with the erratum's bit from the plain body (four uniform colour components, no
 * iterated input), is the punch-through form: the POSITION and ZABS issues, pcoeff first, the
 * atst8 over the draw's feedback words ending phase 1, phase 2 at an even instruction. */
static void stencil_pt_head(const struct sgx535_fs_variant *v)
{
    const uint32_t f1 = epilogue_word(v, SGX535_FS_FEEDBACK1);
    const struct sgx535_fs_iteration *z;
    CHECK(f1 && v->stencil_pt && v->punchthrough && !v->no_color && !v->per_instance);
    CHECK(v->phase2 && !(v->phase2 & 1u) && v->phase2 < v->instruction_count);
    CHECK(v->words[0] == (0xb000c280u | f1) && v->words[1] == 0xf8300004u); /* pcoeff pa3, pa5 */
    CHECK(v->iteration_count == 2 && v->primary == 8);
    z = &v->iteration[1];
    CHECK(z->pa == 4 && z->dwords == 3 && !z->texture && z->douti == 0x0d80e00fu); /* ZABS */
    CHECK(v->iteration[0].pa == 0 && v->iteration[0].dwords == 4 &&
          v->iteration[0].douti == 0x0dc0d00fu); /* the POSITION issue that precedes it */
}
static void stencil_pt_form(const struct sgx535_fs_variant *v)
{
    const uint32_t f0 = epilogue_word(v, SGX535_FS_FEEDBACK0),
                   f1 = epilogue_word(v, SGX535_FS_FEEDBACK1);
    stencil_pt_head(v);
    CHECK(f0 && !v->two_face && !epilogue_word(v, SGX535_FS_FEEDBACK2) &&
          !epilogue_word(v, SGX535_FS_FEEDBACK3) && stencil_pt_atst8(v, f0, f1));
}

/* The links of the plain body with the erratum's bit, for the keys of the colour write: a
 * colour mask or no blend alone stays pass type 4, blending and logic ops are translucent (2).
 * Phase 1 and the pass type only; the colour is checked against the bit-off link by the model. */
static void stencil_pt_link(unsigned mode, bool quiet, struct sgx535_fs_epilogue_key *k)
{
    *k = (struct sgx535_fs_epilogue_key){
        .target = SGX535_FS_TARGET_B8G8R8A8, .colormask = quiet ? 0 : 15, .stencil_pt = 1};
    if (mode == 1) {
        k->blend = 1, k->rgb_src = k->alpha_src = SGX535_FS_SRC_ALPHA;
        k->rgb_dst = k->alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA;
    } else if (mode == 2) {
        k->logic = 1, k->logic_op = 6;
    }
}

/* The model runs the bit-on variant `variant` as the bit-off one `plain` on a quad: where the
 * feedback passes everything, phase 1 and phase 2 give the o0 the one-phase variant gives. */
static void stencil_pt_same_colour(const struct sgx535_fs_epilogue_key *k, unsigned *seed)
{
    static const uint32_t always[2] = {0x0000e001u, 0x0000ee00u}; /* stencil and alpha ALWAYS */
    static struct sgx535_fs_variant on;
    struct sgx535_fs_epilogue_key off = *k;
    off.stencil_pt = 0;
    CHECK(sgx535_fs_link(&body, k, &on) == SGX535_FS_OK);
    for (unsigned i = 0; i < 24; i++) {
        unsigned char sb[4], db[4], kb[4];
        float src[4], z;
        uint32_t two, one;
        bool gone;
        for (unsigned c = 0; c < 4; c++) {
            sb[c] = (unsigned char)rnd(seed), db[c] = (unsigned char)rnd(seed);
            kb[c] = (unsigned char)rnd(seed);
            src[c] = (float)sb[c] / 255.0f;
        }
        variant = on;
        CHECK(epilogue_run(src, bgra(db), bgra(kb), always, 0, 0, &two, &gone, &z) && !gone);
        CHECK(sgx535_fs_link(&body, &off, &variant) == SGX535_FS_OK);
        CHECK(epilogue_run(src, bgra(db), bgra(kb), always, 0, 0, &one, &gone, &z) && !gone);
        CHECK(one == two);
    }
}

/* A stencil writer under a cut mask, opaque colour: pass type 4, the alpha test's form with
 * the verdict ALWAYS. */
static void fs_stencil_pt_opaque(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    struct sgx535_fs_epilogue_key k;
    CHECK(b != NULL);
    if (!b)
        return;
    epilogue_body(b, false, false);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    stencil_pt_link(0, false, &k);
    CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.pass_type == 4);
    stencil_pt_form(&variant);
    /* the bit is 0 or 1 */
    if (POULSBACK_SELFCHECK) {
        k.stencil_pt = 2;
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_ERR_ARGUMENT);
        k.stencil_pt = 1;
    }
    /* the word-for-word alpha test, but for what it tests: pred 0 (no kill) and an ALWAYS
     * verdict in the draw's feedback; and for the two-sided option (ATST8 bit 5) that only the
     * stencil's atst8 has, as the alpha test's is the one captured from EMGD */
    k.stencil_pt = 0, k.alpha_test = 1;
    {
        static struct sgx535_fs_variant alpha;
        const uint32_t at = phase1_end(&variant);
        CHECK(sgx535_fs_link(&body, &k, &alpha) == SGX535_FS_OK && !alpha.stencil_pt);
        CHECK(alpha.instruction_count == variant.instruction_count &&
              alpha.phase2 == variant.phase2);
        CHECK(alpha.words[2u * at] == variant.words[2u * at] &&
              (alpha.words[2u * at + 1u] ^ variant.words[2u * at + 1u]) == 0x20u);
        alpha.words[2u * at + 1u] ^= 0x20u;
        CHECK(
            !memcmp(alpha.words, variant.words, 2u * variant.instruction_count * sizeof(uint32_t)));
    }
    k.alpha_test = 0, k.stencil_pt = 1;
    stencil_pt_same_colour(&k, seed);
    /* a colour mask below 15 keeps pass type 4 */
    for (unsigned mask = 1; mask < 15; mask++) {
        k.colormask = (uint8_t)mask;
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.pass_type == 4 &&
              variant.colormask == mask && variant.stencil_pt);
        stencil_pt_same_colour(&k, seed);
    }
    free(b);
}

/* Blending is translucent: pass type 2, the colour the one-phase variant's. */
static void fs_stencil_pt_blend(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    struct sgx535_fs_epilogue_key k;
    CHECK(b != NULL);
    if (!b)
        return;
    epilogue_body(b, false, false);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    stencil_pt_link(1, false, &k);
    CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.pass_type == 2);
    stencil_pt_form(&variant);
    stencil_pt_same_colour(&k, seed);
    k.rgb_src = k.alpha_src = SGX535_FS_CONSTANT_COLOR;
    k.rgb_dst = k.alpha_dst = SGX535_FS_ONE_MINUS_CONSTANT_COLOR;
    CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK && variant.pass_type == 2);
    stencil_pt_same_colour(&k, seed);
    free(b);
}

/* A logic op is translucent: pass type 2. */
static void fs_stencil_pt_logic(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    struct sgx535_fs_epilogue_key k;
    CHECK(b != NULL);
    if (!b)
        return;
    epilogue_body(b, false, false);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    for (unsigned op = 0; op < 16; op++) {
        stencil_pt_link(2, false, &k);
        k.logic_op = (uint8_t)op;
        if (op == 5)
            continue; /* NOOP writes no colour: the quiet test's */
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK);
        /* COPY is the plain store */
        CHECK(variant.pass_type == (op == 3 ? 4 : 2) && variant.stencil_pt);
        stencil_pt_same_colour(&k, seed);
    }
    free(b);
}

/* The model runs V's two phases on a quad whose target holds TARGET and returns pixel 0's o0
 * (the program's own, before the ISP's byte enables). */
static uint32_t run_phases_over_target(const struct sgx535_fs_variant *v, uint32_t target)
{
    static const float src[4] = {.125f, .5f, .875f, .25f};
    static const uint32_t always[2] = {0x0000e001u, 0x0000ee00u};
    struct sgx535_sim sim;
    memset(&sim, 0, sizeof(sim));
    for (uint32_t c = 1; c < v->constant_count; c++) {
        const struct sgx535_fs_constant *k = &v->constant[c];
        if (k->kind == SGX535_FS_CONSTANT_UNIFORM)
            sim.sa[c] = sgx535_sim_bits(src[k->value & 3u]);
        else if (k->kind == SGX535_FS_CONSTANT_EPILOGUE && k->value != SGX535_FS_BLEND_COLOR)
            sim.sa[c] = always[(k->value - 1u) & 1u];
    }
    for (unsigned p = 0; p < 4; p++)
        sim.pixel[p].o[0] = target;
    CHECK(sgx535_sim_run(&sim, v->words, v->phase2));
    CHECK(sgx535_sim_run(&sim, v->words + 2u * v->phase2, v->instruction_count - v->phase2));
    for (unsigned p = 0; p < 4; p++)
        CHECK(!sim.pixel[p].discarded && sim.pixel[p].o[0] == sim.pixel[0].o[0]);
    return sim.pixel[0].o[0];
}

/* A key that writes no colour (a zero mask, logic NOOP, blend ZERO and ONE) still links the
 * punch-through object, translucent (2) with its tag kept, and its second phase is the masked
 * write of mask 0: o0 keeps what the pass loaded. keep_tag does not change the link. */
static void fs_stencil_pt_quiet(void)
{
    static struct sgx535_fs_variant plain, tagged;
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    const uint32_t target = 0x7a352614u;
    char text[160];
    CHECK(b != NULL);
    if (!b)
        return;
    epilogue_body(b, false, false);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    for (unsigned form = 0; form < 4; form++) {
        struct sgx535_fs_epilogue_key k;
        stencil_pt_link(0, true, &k);
        if (form == 1)
            k.colormask = 15, k.logic = 1, k.logic_op = 5; /* NOOP */
        if (form == 2)
            k.colormask = 15, k.blend = 1, k.rgb_src = k.alpha_src = SGX535_FS_ZERO,
            k.rgb_dst = k.alpha_dst = SGX535_FS_ONE;
        if (form == 3)
            k.target = SGX535_FS_TARGET_RGB8;
        CHECK(sgx535_fs_epilogue_no_color(&k));
        CHECK(sgx535_fs_link(&body, &k, &plain) == SGX535_FS_OK);
        CHECK(plain.pass_type == 2 && !plain.no_color && !plain.colormask && plain.stencil_pt);
        stencil_pt_form(&plain);
        /* the second phase: sop2wm.end o0.bytemask0000, pa0, pa0 */
        CHECK(plain.instruction_count > plain.phase2);
        CHECK(sgx535_sim_text(plain.words[2u * (plain.instruction_count - 1u)],
                              plain.words[2u * (plain.instruction_count - 1u) + 1u], text,
                              sizeof(text)) &&
              strstr(text, "sop2wm") && strstr(text, ".end") &&
              strstr(text, "o0.bytemask0000, pa0, pa0,"));
        CHECK(run_phases_over_target(&plain, target) == target);
        /* a query's keep_tag has no say: the same link */
        k.keep_tag = 1;
        CHECK(sgx535_fs_link(&body, &k, &tagged) == SGX535_FS_OK);
        CHECK(!memcmp(&plain, &tagged, sizeof(plain)));
        /* without the bit the task is omitted, as before */
        k.stencil_pt = 0, k.keep_tag = 0;
        CHECK(sgx535_fs_link(&body, &k, &tagged) == SGX535_FS_OK && tagged.no_color &&
              !tagged.instruction_count && !tagged.stencil_pt);
    }
    free(b);
}

/* A body that already takes the visibility path keeps its link with the bit set: the same words
 * and pass type, no new refusal, stencil_pt 0 for the caller. */
static void stencil_pt_inert(const struct sgx535_fs_epilogue_key *k)
{
    static struct sgx535_fs_variant off, on;
    struct sgx535_fs_epilogue_key plain = *k, faces = *k;
    plain.stencil_pt = plain.two_face = 0;
    faces.two_face = 1;
    const enum sgx535_fs_status status = sgx535_fs_link(&body, &plain, &off);
    for (unsigned two = 0; two < 2; two++) {
        CHECK(sgx535_fs_link(&body, two ? &faces : k, &on) == status);
        if (status != SGX535_FS_OK) {
            CHECK(on.reason == off.reason);
            continue;
        }
        CHECK(!on.stencil_pt && !on.two_face && !memcmp(&on, &off, sizeof(on)));
    }
}

static void fs_stencil_pt_inert(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    for (unsigned form = 0; b && form < 4; form++) {
        /* the plain body with an alpha test in the key, a discard, gl_FragDepth, both of the
         * last two */
        epilogue_body(b, form == 1 || form == 3, form == 2 || form == 3);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        for (unsigned mode = 0; mode < 4; mode++)
            for (unsigned mask = 0; mask < 2; mask++) {
                struct sgx535_fs_epilogue_key k;
                stencil_pt_link(mode == 3 ? 0 : mode, mask == 0, &k);
                k.alpha_test = form == 0;
                if (mode == 3)
                    k.blend = 1, k.rgb_src = SGX535_FS_ONE, k.alpha_src = SGX535_FS_ONE,
                    k.rgb_dst = SGX535_FS_ONE, k.alpha_dst = SGX535_FS_ONE;
                stencil_pt_inert(&k);
            }
    }
    free(b);
}

/* `pred mov r<TEMP>, sa<WORD>` with the EPRED PRED (1 p0, 5 !p0). */
static struct sgx535_use_instruction face_word(uint8_t pred, uint32_t temp, uint32_t word)
{
    return (struct sgx535_use_instruction){.opcode = SGX535_USE_MOV,
                                           .pred = pred,
                                           .skipinv = 1,
                                           .dst = {SGX535_USE_R, (uint8_t)temp, 0},
                                           .src = {{0}, sa_word(word), {0}}};
}

/* The two-face form: V, linked from the plain body with both bits, tests the face and moves the
 * face's feedback words into two temporaries r(T), r(T+1): `test.and p0 = (g16 & 1) == 0`, `p0
 * mov` of FEEDBACK0 and 1, `!p0 mov` of FEEDBACK2 and 3, then one unpredicated `atst8.end pa0,
 * pa0, r(T), r(T+1)` with the two-sided option, phase 2 at an even instruction (a nop aligns
 * it). */
static void stencil_pt_two_face_form(const struct sgx535_fs_variant *v)
{
    const struct sgx535_use_operand facing = {SGX535_USE_G, SGX535_USE_G_FACING, 0},
                                    one = {SGX535_USE_IMM, 1, 0};
    const struct sgx535_use_instruction test = {.opcode = SGX535_USE_TEST,
                                                .skipinv = 1,
                                                .alu = SGX535_USE_ALU_AND,
                                                .test = SGX535_USE_TEST_EQ,
                                                .src = {{0}, facing, one}};
    uint32_t f[4], at, t;
    for (unsigned i = 0; i < 4; i++)
        f[i] = epilogue_word(v, SGX535_FS_FEEDBACK0 + i);
    stencil_pt_head(v);
    CHECK(v->two_face && f[0] && f[1] && f[2] && f[3]);
    CHECK(f[0] != f[2] && f[1] != f[3] && f[0] != f[3] && f[1] != f[2]);
    at = phase1_end(v);
    CHECK(at >= 6);
    /* the temporaries: the first move's */
    for (t = 0; t + 1 < SGX535_FS_TEMPS; t++) {
        const struct sgx535_use_instruction first = face_word(1, t, f[0]);
        if (instruction_is(v, at - 4u, &first))
            break;
    }
    CHECK(t + 1 < SGX535_FS_TEMPS && v->temps >= t + 2u);
    {
        const struct sgx535_use_instruction movs[4] = {
            face_word(1, t, f[0]), face_word(1, t + 1u, f[1]), face_word(5, t, f[2]),
            face_word(5, t + 1u, f[3])};
        const struct sgx535_use_instruction atst8 =
            atst8_over(0, 1, 1, (struct sgx535_use_operand){SGX535_USE_R, (uint8_t)t, 0},
                       (struct sgx535_use_operand){SGX535_USE_R, (uint8_t)(t + 1u), 0});
        CHECK(instruction_is(v, at, &atst8));
        for (unsigned i = 0; i < 4; i++)
            CHECK(instruction_is(v, at - 4u + i, &movs[i]));
        CHECK(instruction_is(v, at - 5u, &test));
    }
    CHECK(!stencil_pt_atst8(v, f[0], f[1]));
}

/* The model runs V's two phases on a quad whose pixel P is on the face G16[P] bit 0 names (set:
 * the second), with the feedback words WORDS = {FEEDBACK0, 1, 2, 3}: each pixel's o0 and
 * whether the visibility test discarded it. */
static void two_face_run(const struct sgx535_fs_variant *v, const uint32_t words[4],
                         const uint32_t g16[4], uint32_t target, uint32_t o0[4], bool gone[4])
{
    static const float src[4] = {.125f, .5f, .875f, .25f};
    struct sgx535_sim sim;
    memset(&sim, 0, sizeof(sim));
    for (uint32_t c = 1; c < v->constant_count; c++) {
        const struct sgx535_fs_constant *k = &v->constant[c];
        if (k->kind == SGX535_FS_CONSTANT_UNIFORM)
            sim.sa[c] = sgx535_sim_bits(src[k->value & 3u]);
        else if (k->kind == SGX535_FS_CONSTANT_EPILOGUE && k->value != SGX535_FS_BLEND_COLOR)
            sim.sa[c] = words[k->value - SGX535_FS_FEEDBACK0];
    }
    for (unsigned p = 0; p < 4; p++)
        sim.pixel[p].o[0] = target, sim.pixel[p].g16 = g16[p];
    CHECK(sgx535_sim_run(&sim, v->words, v->phase2));
    CHECK(sgx535_sim_run(&sim, v->words + 2u * v->phase2, v->instruction_count - v->phase2));
    for (unsigned p = 0; p < 4; p++)
        o0[p] = sim.pixel[p].o[0], gone[p] = sim.pixel[p].discarded;
}

/* Two faces that feed back different references and masks: the link tests the face in the
 * pixel program and takes each face's words, for every colour write of the one-face variant
 * (pass type 4, 2 for blending, a logic op and a draw that writes no colour). */
static void fs_stencil_pt_two_face(void)
{
    static struct sgx535_fs_variant one, two;
    /* bit 0 of g16 is the face: set on the pixels 1 and 3 */
    static const uint32_t g16[4] = {0x10, 0x03, 0xfffffffe, 0x05};
    const uint32_t target = 0x7a352614u;
    uint32_t always[2], never[2];
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    sgx535_fs_feedback_words(&(struct sgx535_fs_feedback){.alpha_func = 7}, always);
    sgx535_fs_feedback_words(&(struct sgx535_fs_feedback){.alpha_func = 0}, never);
    epilogue_body(b, false, false);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    for (unsigned mode = 0; mode < 3; mode++)
        for (unsigned quiet = 0; quiet < 2; quiet++) {
            struct sgx535_fs_epilogue_key k;
            uint32_t o0[4], want;
            bool gone[4];
            stencil_pt_link(mode, quiet, &k);
            k.two_face = 0;
            CHECK(sgx535_fs_link(&body, &k, &one) == SGX535_FS_OK && one.stencil_pt);
            k.two_face = 1;
            CHECK(sgx535_fs_link(&body, &k, &two) == SGX535_FS_OK && two.stencil_pt);
            CHECK(two.pass_type == (mode || quiet ? 2 : 4) && two.pass_type == one.pass_type);
            CHECK(two.colormask == one.colormask && !two.no_color);
            stencil_pt_two_face_form(&two);
            want = run_phases_over_target(&one, target);
            /* the first face's words pass, the second's fail: the second face's pixels are
             * discarded; the others keep the one-face variant's colour */
            two_face_run(&two, (uint32_t[4]){always[0], always[1], never[0], never[1]}, g16, target,
                         o0, gone);
            for (unsigned p = 0; p < 4; p++) {
                CHECK(gone[p] == (bool)(g16[p] & 1u));
                CHECK(gone[p] || o0[p] == want);
            }
            /* and the other way round: a swapped predicate or pair of words fails one */
            two_face_run(&two, (uint32_t[4]){never[0], never[1], always[0], always[1]}, g16, target,
                         o0, gone);
            for (unsigned p = 0; p < 4; p++) {
                CHECK(gone[p] == !(g16[p] & 1u));
                CHECK(gone[p] || o0[p] == want);
            }
            /* the bit means nothing without stencil_pt, and is 0 or 1 */
            k.stencil_pt = 0;
            CHECK(sgx535_fs_link(&body, &k, &two) == SGX535_FS_OK && !two.stencil_pt &&
                  !two.two_face && !epilogue_word(&two, SGX535_FS_FEEDBACK2));
            k.two_face = 0;
            CHECK(sgx535_fs_link(&body, &k, &one) == SGX535_FS_OK);
            CHECK(!memcmp(&one, &two, sizeof(one)));
            if (POULSBACK_SELFCHECK && !mode && !quiet) {
                k.stencil_pt = 1, k.two_face = 2;
                CHECK(sgx535_fs_link(&body, &k, &two) == SGX535_FS_ERR_ARGUMENT);
            }
        }
    free(b);
}

/* Render's ordinary premultiplied equations, with independently rounded
 * UNORM8 products (Renderproto 0.11 section 8; pixman's UN8 multiply). Each
 * equation covers every source/destination alpha pair, including opaque
 * targets whose stored high byte is not the destination alpha. */
static void rounded_blend_terms(void)
{
    static const uint8_t factor[13][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 3}, {5, 1}, {4, 0}, {0, 2},
                                          {5, 0}, {0, 3}, {4, 3}, {5, 2}, {5, 3}, {1, 1}};
    static const uint8_t native[] = {SGX535_FS_ZERO,      SGX535_FS_ONE,
                                     SGX535_FS_SRC_ALPHA, SGX535_FS_ONE_MINUS_SRC_ALPHA,
                                     SGX535_FS_DST_ALPHA, SGX535_FS_ONE_MINUS_DST_ALPHA};
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    const uint32_t feedback[2] = {0, 0};
    CHECK(b != NULL);
    if (!b)
        return;
    epilogue_body(b, false, false);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    for (unsigned opaque = 0; opaque < 2; opaque++)
        for (unsigned op = 0; op < 13; op++) {
            struct sgx535_fs_epilogue_key k = {.target = opaque ? SGX535_FS_TARGET_RGB8
                                                                : SGX535_FS_TARGET_B8G8R8A8,
                                               .colormask = 15,
                                               .blend = 1,
                                               .rgb_src = native[factor[op][0]],
                                               .rgb_dst = native[factor[op][1]],
                                               .alpha_src = native[factor[op][0]],
                                               .alpha_dst = native[factor[op][1]],
                                               .rounding = SGX535_FS_ROUND_TERMS};
            CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK);
            CHECK(variant.constant_count == body.constant_count);
            for (unsigned a = 0; a < 256; a++)
                for (unsigned d = 0; d < 256; d++) {
                    const unsigned da = opaque ? 255 : d;
                    const unsigned coeff[] = {0, 255, a, 255 - a, da, 255 - da};
                    const unsigned char s[4] = {(unsigned char)a, (unsigned char)(a / 2),
                                                (unsigned char)(a * 73 / 255), (unsigned char)a};
                    const unsigned char dst[4] = {(unsigned char)(d * 149 / 255), (unsigned char)d,
                                                  (unsigned char)(d / 3), (unsigned char)d};
                    float src[4], z;
                    uint32_t got = bgra(dst);
                    bool gone;
                    for (unsigned c = 0; c < 4; c++)
                        src[c] = (float)s[c] / 255.0f;
                    if (!variant.no_color)
                        CHECK(epilogue_run(src, got, 0, feedback, 0, 0, &got, &gone, &z) && !gone);
                    for (unsigned c = 0; c < (opaque ? 3u : 4u); c++) {
                        unsigned want = ((unsigned)s[c] * coeff[factor[op][0]] + 127) / 255 +
                                        ((unsigned)dst[c] * coeff[factor[op][1]] + 127) / 255;
                        if (want > 255)
                            want = 255;
                        CHECK((got >> (8u * (unsigned)"\2\1\0\3"[c]) & 255u) == want);
                    }
                }
        }
    /* The confirmed dual-fraction rounding witness distinguishes the two
     * policies; it also catches overwriting As before the destination term. */
    struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                       .colormask = 15,
                                       .blend = 1,
                                       .rgb_src = SGX535_FS_DST_ALPHA,
                                       .rgb_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA,
                                       .alpha_src = SGX535_FS_DST_ALPHA,
                                       .alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA};
    const float src[4] = {117.0f / 255, 68.0f / 255, 27.0f / 255, 128.0f / 255};
    for (unsigned mode = 0; mode < 2; mode++) {
        uint32_t got;
        bool gone;
        float z;
        k.rounding = (uint8_t)mode;
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK);
        CHECK(epilogue_run(src, 0x40152010u, 0, feedback, 0, 0, &got, &gone, &z));
        CHECK(got == (mode ? 0x4027210fu : 0x4028210fu));
    }
    /* Per-term factors do not consume a blend-colour SA; genuine constant
     * factors still refuse when the existing SA budget is full. */
    body.constant_count = SGX535_FS_MAX_CONSTANTS;
    CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK &&
          variant.constant_count == SGX535_FS_MAX_CONSTANTS);
    k.rgb_src = SGX535_FS_CONSTANT_COLOR;
    CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_ERR_LIMIT);
    k.rounding = SGX535_FS_ROUND_TERMS + 1u;
    CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_ERR_ARGUMENT);
    free(b);
}

/* The blend colour is a SOPWM source (SA 0-63) and the feedback words are ATST8 sources
 * (SA 0-127): a visible body with 62 words and a constant-colour blend keeps the colour in
 * sa63 and the feedback above it. SRC_ALPHA_SATURATE premultiplied for reverse subtract reads
 * no blend colour, so it takes no SA. */
static void blend_color_below_feedback(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    const struct sgx535_fs_feedback fb = {.depth_func = 7, .stencil_func = 7, .alpha_func = 7};
    struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                       .colormask = 15,
                                       .alpha_test = 1,
                                       .blend = 1,
                                       .rgb_src = SGX535_FS_CONSTANT_COLOR,
                                       .rgb_dst = SGX535_FS_ZERO,
                                       .alpha_src = SGX535_FS_CONSTANT_ALPHA,
                                       .alpha_dst = SGX535_FS_ZERO};
    const float src[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    uint32_t words[2], got = 0;
    bool gone;
    float z;
    int colour = -1;
    CHECK(b != NULL);
    if (!b)
        return;
    epilogue_body(b, false, false);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    for (uint32_t c = body.constant_count; c < 63u; c++)
        body.constant[c] = (struct sgx535_fs_constant){SGX535_FS_CONSTANT_LITERAL, c};
    body.constant_count = 63u;
    CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK);
    for (uint32_t c = body.constant_count; c < variant.constant_count; c++)
        if (variant.constant[c].kind == SGX535_FS_CONSTANT_EPILOGUE &&
            variant.constant[c].value == SGX535_FS_BLEND_COLOR)
            colour = (int)c;
    CHECK(colour == 63);
    sgx535_fs_feedback_words(&fb, words);
    CHECK(epilogue_run(src, 0x11223344u, 0x80402010u, words, 0, 0, &got, &gone, &z) && !gone &&
          got == 0x80402010u);
    k = (struct sgx535_fs_epilogue_key){.target = SGX535_FS_TARGET_B8G8R8A8,
                                        .colormask = 15,
                                        .blend = 1,
                                        .rgb_src = SGX535_FS_SRC_ALPHA_SATURATE,
                                        .rgb_dst = SGX535_FS_ONE,
                                        .rgb_eq = SGX535_FS_EQ_REVERSE_SUBTRACT,
                                        .alpha_src = SGX535_FS_ONE,
                                        .alpha_dst = SGX535_FS_ZERO};
    CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK &&
          variant.constant_count == body.constant_count);
    free(b);
}

static void normalized_shadow_programs(unsigned *seed)
{
    static const uint8_t result[] = {SGX535_FS_RESULT_U8X4, SGX535_FS_RESULT_U16,
                                     SGX535_FS_RESULT_F32, SGX535_FS_RESULT_D24S8};
    static const float reference[] = {-1.0f, 0.0f, 1.0f, 2.0f};
    /* Independent GL comparison truth table: depth 0/1, normalized R 0/1,
     * then NEVER, LESS, EQUAL, LEQUAL, GREATER, NOTEQUAL, GEQUAL, ALWAYS. */
    static const uint8_t expected[2][2][8] = {{{0, 0, 1, 1, 0, 0, 1, 1}, {0, 0, 0, 0, 1, 1, 1, 1}},
                                              {{0, 1, 0, 1, 0, 1, 0, 1}, {0, 0, 1, 1, 0, 0, 1, 1}}};
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned format = 0; format < sizeof(result); ++format)
        for (unsigned function = 0; function < 8; ++function) {
            struct sgx535_fs_key key = key4();
            b->n = 0;
            key.sampler[2].result = result[format];
            key.sampler[2].compare = (uint8_t)(function + 1u);
            key.sampler[2].swizzle[0] = key.sampler[2].swizzle[1] = key.sampler[2].swizzle[2] =
                SGX535_FS_SWIZZLE_R;
            key.sampler[2].swizzle[3] = SGX535_FS_SWIZZLE_ONE;
            const uint16_t u = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0));
            const uint16_t v = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1));
            const uint16_t r = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 2));
            const uint16_t tex =
                add(b, I(.op = SGX535_FS_TEX, .index = 2, .dim = 2, .imm = 1, .src = {u, v, r}));
            texel_outputs(b, tex);
            CHECK(run("normalized-shadow-unbounded-reference", b->ir, b->n, &key, 16, seed));
            /* CLAMP_TO_BORDER on S, T and both: the border depth's pass outside */
            for (unsigned axes = 1; axes < 4; axes++) {
                key.sampler[2].wrap[0] = axes & 1u ? SGX535_FS_WRAP_BORDER : SGX535_FS_WRAP_HW;
                key.sampler[2].wrap[1] = axes & 2u ? SGX535_FS_WRAP_BORDER : SGX535_FS_WRAP_HW;
                CHECK(run("nearest-shadow-border", b->ir, b->n, &key, 16, seed));
            }
            key.sampler[2].wrap[0] = key.sampler[2].wrap[1] = SGX535_FS_WRAP_HW;
            b->ir[r] = I(.op = SGX535_FS_UNIFORM, .index = 9);
            CHECK(
                run("normalized-shadow-unbounded-uniform-reference", b->ir, b->n, &key, 16, seed));
            for (unsigned depth = 0; depth < 2; ++depth) {
                endpoint_depth = (int)depth;
                for (unsigned value = 0; value < sizeof(reference) / sizeof(reference[0]);
                     ++value) {
                    b->ir[r] = I(.op = SGX535_FS_CONST, .imm = sgx535_sim_bits(reference[value]));
                    const bool passed =
                        run("normalized-shadow-endpoint", b->ir, b->n, &key, 1, seed);
                    CHECK(passed);
                    if (!passed)
                        continue;
                    struct inputs input = {0};
                    struct sgx535_sim sim;
                    load(&sim, &key, &input);
                    CHECK(sgx535_sim_run(&sim, variant.words, variant.instruction_count));
                    const uint32_t rgba =
                        expected[depth][value / 2u][function] ? UINT32_MAX : UINT32_C(0xff000000);
                    for (unsigned pixel = 0; pixel < 4; ++pixel)
                        CHECK(sim.pixel[pixel].o[0] == rgba);
                }
            }
            endpoint_depth = -1;
        }
    free(b);
}

/* A plain sampler's read of a depth texture whose state compares returns the depth: the program of
 * the same state without a compare, for a direct, a computed, a bilinear (bordered too) and a depth
 * chain's read. */
static void plain_reads_of_compare_state(void)
{
    static struct sgx535_fs_program plain, state;
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned form = 0; form < 5; form++)
        for (unsigned function = 0; function < 8; function++) {
            struct sgx535_fs_key key = key4();
            struct sgx535_fs_sampler *s = &key.sampler[2];
            s->result = SGX535_FS_RESULT_D24S8;
            s->linear = form >= 2;
            s->wrap[0] = s->wrap[1] = form == 3 ? SGX535_FS_WRAP_BORDER : SGX535_FS_WRAP_HW;
            s->depth_levels = form == 4 ? 4 : 0;
            b->n = 0;
            uint16_t u = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0));
            const uint16_t v = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1));
            if (form == 1)
                u = add(b, I(.op = SGX535_FS_FRACT, .src = {u}));
            texel_outputs(b, add(b, I(.op = SGX535_FS_TEX, .index = 2, .dim = 2, .src = {u, v})));
            CHECK(sgx535_fs_compile(b->ir, b->n, &key, &plain) == SGX535_FS_OK);
            CHECK((plain.iteration[plain.iteration_count - 1u].texture != 0) == (form == 0));
            s->compare = (uint8_t)(function + 1u);
            CHECK(sgx535_fs_compile(b->ir, b->n, &key, &state) == SGX535_FS_OK);
            CHECK(state.instruction_count == plain.instruction_count &&
                  state.constant_count == plain.constant_count &&
                  !memcmp(state.words, plain.words, plain.instruction_count * 8u) &&
                  !memcmp(state.constant, plain.constant,
                          plain.constant_count * sizeof(plain.constant[0])));
        }
    free(b);
}

/* A bilinear shadow read of a D24S8 texture (GL 2.1 3.8.14): the interpreter's sum of each
 * tap's weight times its pass of the clamped reference, for GL's eight functions, clamped to the
 * edge, CLAMP_TO_BORDER and GL_CLAMP (an outside tap's share the border depth's pass), REPEAT and
 * MIRRORED_REPEAT (each tap wrapped), depth read through R, LUMINANCE's and ALPHA's swizzles. */
static void linear_shadow_programs(unsigned *seed)
{
    static const uint8_t wraps[] = {SGX535_FS_WRAP_HW, SGX535_FS_WRAP_BORDER, SGX535_FS_WRAP_CLAMP,
                                    SGX535_FS_WRAP_REPEAT, SGX535_FS_WRAP_MIRRORED};
    static const uint8_t swizzles[3][4] = {
        {0, 0, 0, 0},
        {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_ONE},
        {SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ZERO,
         SGX535_FS_SWIZZLE_R}};
    struct builder *b = calloc(1, sizeof(*b));
    char name[64];
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned function = 0; function < 8; function++)
        for (unsigned w = 0; w < sizeof(wraps); w++)
            for (unsigned z = 0; z < 3; z++) {
                struct sgx535_fs_key key = key4();
                struct sgx535_fs_sampler *s = &key.sampler[2];
                s->result = SGX535_FS_RESULT_D24S8;
                s->linear = 1;
                s->compare = (uint8_t)(function + 1u);
                s->wrap[0] = s->wrap[1] = wraps[w];
                memcpy(s->swizzle, swizzles[z], 4);
                b->n = 0;
                const uint16_t u = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0)),
                               v = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1)),
                               r = add(b, I(.op = SGX535_FS_FRACT,
                                            .src = {add(b, I(.op = SGX535_FS_INPUT, .index = 1,
                                                             .comp = 2))})),
                               tex = add(b, I(.op = SGX535_FS_TEX, .index = 2, .dim = 2, .imm = 1,
                                              .src = {u, v, r}));
                texel_outputs(b, tex);
                snprintf(name, sizeof(name), "linear-shadow-%u-%u-%u", function, w, z);
                CHECK(run(name, b->ir, b->n, &key, 16, seed));
            }
    free(b);
}

/* The volume reads' program: sampler 3 at varying 2's S, T and R, the four channels out; the
 * read's index. */
/* Sampler 3's read at varying 2's S, T, R; with BIAS nonzero a texture3D(..., bias) of that
 * literal. */
static uint16_t volume_read_bias(struct builder *b, float bias)
{
    uint16_t coordinate[3];
    b->n = 0;
    for (unsigned k = 0; k < 3; ++k)
        coordinate[k] = add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = (uint8_t)k));
    const uint16_t shift = bias != 0.0f ? constf(b, bias) : 0,
                   tex = add(b, I(.op = SGX535_FS_TEX, .index = 3, .dim = 3,
                                  .comp = bias != 0.0f ? SGX535_FS_TEX_BIAS : 0,
                                  .src = {coordinate[0], coordinate[1], coordinate[2], shift}));
    texel_outputs(b, tex);
    return tex;
}

static uint16_t volume_read(struct builder *b)
{
    return volume_read_bias(b, 0.0f);
}

static void volume_border_programs(unsigned *seed)
{
    static const uint8_t results[] = {SGX535_FS_RESULT_U8X4, SGX535_FS_RESULT_U8,
                                      SGX535_FS_RESULT_U88, SGX535_FS_RESULT_F16X4,
                                      SGX535_FS_RESULT_F32X4};
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned result = 0; result < sizeof(results); ++result)
        for (unsigned mask = 1; mask < 8; ++mask) {
            struct sgx535_fs_key key = key4();
            key.sampler[3].result = results[result];
            for (unsigned k = 0; k < 3; ++k)
                key.sampler[3].wrap[k] = mask >> k & 1u ? SGX535_FS_WRAP_BORDER : SGX535_FS_WRAP_HW;
            const uint16_t tex = volume_read(b);
            char name[64];
            snprintf(name, sizeof(name), "volume-border-%u-%u", result, mask);
            CHECK(run(name, b->ir, b->n, &key, 16, seed));
            if (mask & 4u) {
                key.sampler[3].wrap[2] = SGX535_FS_WRAP_REPEAT;
                CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_ARGUMENT);
                key.sampler[3].wrap[2] =
                    SGX535_FS_WRAP_CLAMP; /* GL_CLAMP on R: linear reads only */
                CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_ARGUMENT);
                key.sampler[3].wrap[2] = SGX535_FS_WRAP_BORDER;
                /* a linear read of one plane is the trilinear form (volume_linear_in_use); a
                 * texture of more planes has none */
                key.sampler[3].linear = 1;
                CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) ==
                      (sgx535_fs_planes(&key.sampler[3]) == 1 ? SGX535_FS_OK
                                                              : SGX535_FS_ERR_UNSUPPORTED));
                key.sampler[3].linear = 0;
                b->ir[tex].dim = 2;
                CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_ARGUMENT);
            }
        }
    /* No negative denormal: the USSE flushes denormals to zero of their sign (measured on
     * two machines), so c * N of -denormal is -0 there and GL's border becomes
     * texel 0; -2^-30 keeps the boundary below zero in normal range. */
    const float edge[] = {-0x1p-30f,
                          -0.0f,
                          0.0f,
                          nextafterf(0.0f, 1.0f),
                          nextafterf(1.0f, 0.0f),
                          1.0f,
                          nextafterf(1.0f, 2.0f)};
    for (unsigned dimensions = 2; dimensions <= 3; ++dimensions)
        for (unsigned axis = 0; axis < dimensions; ++axis)
            for (unsigned value = 0; value < sizeof(edge) / sizeof(edge[0]); ++value) {
                struct sgx535_fs_key key = key4();
                uint16_t coordinate[3] = {0};
                b->n = 0;
                for (unsigned k = 0; k < dimensions; ++k) {
                    key.sampler[3].wrap[k] = SGX535_FS_WRAP_BORDER;
                    coordinate[k] = constf(b, k == axis ? edge[value] : .5f);
                }
                const uint16_t tex =
                    add(b, I(.op = SGX535_FS_TEX, .index = 3, .dim = (uint8_t)dimensions,
                             .src = {coordinate[0], coordinate[1], coordinate[2]}));
                texel_outputs(b, tex);
                CHECK(run("volume-nearest-border-boundary", b->ir, b->n, &key, 1, seed));
            }
    free(b);
}

/* The wrap sweep's read: sampler 3 at a varying's S and T, the four channels out. */
static void wrap_read(struct builder *b)
{
    b->n = 0;
    const uint16_t x = add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = 0)),
                   y = add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = 1)),
                   tex = add(b, I(.op = SGX535_FS_TEX, .index = 3, .dim = 2, .src = {x, y}));
    texel_outputs(b, tex);
}

/* A gamma read in USE: one smp a read, whose two words hold the decoded texel, under every level
 * operand and wrap; the unit's filter changes its words alone. USE filters or compares none. */
static void gamma_reads(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    char name[64];
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned form = 0; form < 2u * 3u * 16u; form++) {
        const unsigned dim = 2u + form % 2u, comp = form / 2u % 3u, wraps = form / 6u;
        struct sgx535_fs_key key = key4();
        uint16_t at[4];
        unsigned reads = 0, logs = 0;
        key.sampler[3].result = SGX535_FS_RESULT_U16X4;
        key.sampler[3].storage = SGX535_FS_RESULT_U8X4;
        key.sampler[3].wrap[0] = (uint8_t)(wraps % 4u);
        key.sampler[3].wrap[1] = (uint8_t)(wraps / 4u);
        if (dim == 3) /* a volume wraps in the unit, but for a border */
            for (unsigned k = 0; k < 3; k++)
                key.sampler[3].wrap[k] =
                    (wraps >> k & 1u) ? SGX535_FS_WRAP_BORDER : SGX535_FS_WRAP_HW;
        b->n = 0;
        for (unsigned k = 0; k < 3; k++)
            at[k] = add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = (uint8_t)k));
        at[0] = op2(b, SGX535_FS_MUL, at[0], at[1]);
        at[3] = constf(b, 1.25f);
        if (dim == 2)
            at[2] = at[3];
        texel_outputs(b, add(b, I(.op = SGX535_FS_TEX, .index = 3, .dim = (uint8_t)dim,
                                  .comp = (uint8_t)comp, .src = {at[0], at[1], at[2], at[3]})));
        snprintf(name, sizeof(name), "gamma-%u-%u-%u", dim, comp, wraps);
        CHECK(run(name, b->ir, b->n, &key, 8, seed));
        for (uint32_t i = 0; i < body.instruction_count; i++) {
            reads += body.words[2 * i + 1] >> 27 == 28u;
            logs += body.words[2 * i + 1] >> 27 == SGX535_USE_FLOG;
        }
        CHECK(reads == 1 && !logs);
        key.sampler[3].linear = 1;
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED &&
              !strncmp(body.reason, "USE's filter or a compare of a gamma result", 43));
    }
    free(b);
}

/* The gradient of a texel, and a texel beside a gradient, for what the unit returns and what USE
 * makes of it. run() asks the valid pixels of a partly covered quad too: USE's part of the read must
 * run in the invalid ones. */
static void reads_beside_gradients(unsigned *seed)
{
    static const struct {
        uint8_t dim;
        struct sgx535_fs_sampler form;
    } reads[] = {
        {2, {.result = SGX535_FS_RESULT_U8X4}},
        {2, {.result = SGX535_FS_RESULT_U88}},
        {2, {.result = SGX535_FS_RESULT_U16}},
        {2, {.result = SGX535_FS_RESULT_F32}},
        {2, {.result = SGX535_FS_RESULT_F16X4}},
        {2, {.result = SGX535_FS_RESULT_F32X4}},
        {2, {.result = SGX535_FS_RESULT_U16X4, .storage = SGX535_FS_RESULT_U8X4}},
        {2, {.wrap = {SGX535_FS_WRAP_MIRRORED, SGX535_FS_WRAP_BORDER}}},
        {2, {.linear = 1}},
        {2, {.linear = 1, .result = SGX535_FS_RESULT_F16X4}},
        {2, {.linear = 1, .wrap = {SGX535_FS_WRAP_CLAMP, SGX535_FS_WRAP_BORDER}}},
        {2, {.result = SGX535_FS_RESULT_D24S8, .compare = 4}},
        {3, {.result = SGX535_FS_RESULT_U8X4}},
        {3, {.result = SGX535_FS_RESULT_U16X4, .storage = SGX535_FS_RESULT_U8X4}},
    };
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned k = 0; k < sizeof(reads) / sizeof(*reads); k++)
        for (unsigned comp = SGX535_FS_TEX_IMPLICIT; comp <= SGX535_FS_TEX_LOD; comp++) {
            struct sgx535_fs_key key = key4();
            uint16_t at[4], c[2];
            char name[48];
            key.sampler[3] = reads[k].form;
            b->n = 0;
            for (unsigned i = 0; i < 4; i++)
                at[i] = add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = (uint8_t)i));
            at[0] = op2(b, SGX535_FS_MUL, at[0], at[1]);
            const uint16_t texel = add(
                b, I(.op = SGX535_FS_TEX, .index = 3, .dim = reads[k].dim, .comp = (uint8_t)comp,
                     .imm = reads[k].form.compare != 0, .src = {at[0], at[1], at[2], at[3]}));
            for (unsigned i = 0; i < 2; i++)
                c[i] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)i, .src = {texel}));
            outputs(b, op1(b, SGX535_FS_DDX, c[0]), op1(b, SGX535_FS_DDY, c[0]),
                    op2(b, SGX535_FS_MUL, c[0], op1(b, SGX535_FS_DDX, at[1])), c[0]);
            snprintf(name, sizeof(name), "read-beside-gradients-%u-%u", k, comp);
            CHECK(run(name, b->ir, b->n, &key, 30, seed));
            CHECK(body.uses_derivatives);
        }
    free(b);
}

/* Texture reads: every result class through several swizzles, direct and
 * dependent; shadow reads with GL's eight functions; NPOT wrap in USE. */
static void texture_programs(unsigned *seed)
{
    static const uint8_t swizzles[5][4] = {
        {0, 0, 0, 0}, /* as stored */
        {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_R,
         SGX535_FS_SWIZZLE_ONE}, /* L */
        {SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ZERO,
         SGX535_FS_SWIZZLE_R}, /* A */
        {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_R,
         SGX535_FS_SWIZZLE_R}, /* I */
        {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_R,
         SGX535_FS_SWIZZLE_G}, /* LA */
    };
    struct builder *b = calloc(1, sizeof(*b));
    char name[64];
    for (unsigned result = 0; result <= SGX535_FS_RESULT_U16X4; result++)
        for (unsigned z = 0; z < 5; z++)
            for (unsigned dependent = 0; dependent < 2; dependent++) {
                struct sgx535_fs_key key = key4();
                uint16_t x, y, tex;
                key.sampler[1].result = (uint8_t)result;
                memcpy(key.sampler[1].swizzle, swizzles[z], 4);
                b->n = 0;
                x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
                y = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1));
                if (dependent)
                    y = add(b, I(.op = SGX535_FS_MUL, .src = {y, x}));
                tex = add(b, I(.op = SGX535_FS_TEX, .index = 1, .dim = 2, .src = {x, y}));
                texel_outputs(b, tex);
                snprintf(name, sizeof(name), "read-%u-%u-%u", result, z, dependent);
                CHECK(run(name, b->ir, b->n, &key, 8, seed));
            }
    /* shadow: depth in F32, U16, a U8X4 R or a D24S8 word; ref from a
     * varying; depth modes */
    for (unsigned result = 0; result < 4; result++)
        for (unsigned compare = 0; compare <= 8; compare++)
            for (unsigned z = 0; z < 4; z += 1) {
                static const uint8_t depth_forms[4] = {SGX535_FS_RESULT_U8X4, SGX535_FS_RESULT_U16,
                                                       SGX535_FS_RESULT_F32,
                                                       SGX535_FS_RESULT_D24S8};
                struct sgx535_fs_key key = key4();
                uint16_t x, y, ref, tex;
                key.sampler[2].result = depth_forms[result];
                key.sampler[2].compare = (uint8_t)compare;
                memcpy(key.sampler[2].swizzle, swizzles[z], 4);
                b->n = 0;
                x = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0));
                y = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1));
                ref = add(b, I(.op = SGX535_FS_FRACT,
                               .src = {add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 2))}));
                tex = add(
                    b, I(.op = SGX535_FS_TEX, .index = 2, .dim = 2, .imm = 1, .src = {x, y, ref}));
                texel_outputs(b, tex);
                snprintf(name, sizeof(name), "shadow-%u-%u-%u", result, compare, z);
                CHECK(run(name, b->ir, b->n, &key, 8, seed));
            }
    normalized_shadow_programs(seed);
    linear_shadow_programs(seed);
    plain_reads_of_compare_state();
    /* NPOT REPEAT, MIRRORED_REPEAT, CLAMP_TO_BORDER and GL_CLAMP in USE, both
     * axes, coordinates past [0, 1] */
    for (unsigned s = 0; s <= SGX535_FS_WRAP_CLAMP; s++)
        for (unsigned u = 0; u <= SGX535_FS_WRAP_CLAMP; u++) {
            struct sgx535_fs_key key = key4();
            key.sampler[3].wrap[0] = (uint8_t)s, key.sampler[3].wrap[1] = (uint8_t)u;
            wrap_read(b);
            snprintf(name, sizeof(name), "wrap-%u-%u", s, u);
            CHECK(run(name, b->ir, b->n, &key, 8, seed));
            /* the same reads filtered bilinearly in USE, a border per tap */
            key.sampler[3].linear = 1;
            snprintf(name, sizeof(name), "linear-%u-%u", s, u);
            CHECK(run(name, b->ir, b->n, &key, 8, seed));
            /* A packed depth tap is decoded before bilinear weighting,
             * including the outside contribution of CLAMP/BORDER taps. */
            key.sampler[3].result = SGX535_FS_RESULT_D24S8;
            snprintf(name, sizeof(name), "linear-depth24-%u-%u", s, u);
            CHECK(run(name, b->ir, b->n, &key, 8, seed));
        }
    volume_border_programs(seed);
    gamma_reads(seed);
    reads_beside_gradients(seed);
    /* no instructions: a shader that writes no colour (piglit glsl-fs-multiple-builtins) */
    {
        struct sgx535_fs_key key = key4();
        CHECK(run("empty", b->ir, 0, &key, 2, seed));
    }
    /* an int and a bool uniform as Mesa stores them (piglit glsl-fs-uniform-bool-1) */
    {
        struct sgx535_fs_key key = key4();
        uint16_t flag, count;
        b->n = 0;
        flag = add(b, I(.op = SGX535_FS_UNIFORM, .comp = 2, .index = 61));
        count = add(b, I(.op = SGX535_FS_UNIFORM, .comp = 1, .index = 62));
        outputs(b, flag, op2(b, SGX535_FS_MUL, count, constf(b, 0.125f)),
                add(b, I(.op = SGX535_FS_SEL, .src = {flag, constf(b, 0.25f), constf(b, 0.75f)})),
                constf(b, 1.0f));
        CHECK(run("uniform-kinds", b->ir, b->n, &key, 16, seed));
    }
    /* piglit glsl-fs-discard-04: for (i < j) { if (i > k) continue; discard; },
     * j and k uniform: the kill flag must hold from the program's start */
    for (unsigned round = 0; round < 2; round++) {
        struct sgx535_fs_key key = key4();
        uint16_t j, k, i, c;
        b->n = 0;
        j = add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(round ? 5 : 6)));
        k = add(b, I(.op = SGX535_FS_UNIFORM, .index = 7));
        add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {add(b, I(.op = SGX535_FS_CONST))}));
        add(b, I(.op = SGX535_FS_LOOP));
        i = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
        c = add(b, I(.op = SGX535_FS_SGE, .src = {i, j}));
        add(b, I(.op = SGX535_FS_IF, .src = {c}));
        add(b, I(.op = SGX535_FS_BREAK));
        add(b, I(.op = SGX535_FS_ENDIF));
        add(b, I(.op = SGX535_FS_STORE, .index = 0,
                 .src = {
                     add(b, I(.op = SGX535_FS_ADD,
                              .src = {i, add(b, I(.op = SGX535_FS_CONST, .imm = 0x3f800000u))}))}));
        c = add(b, I(.op = SGX535_FS_SLT, .src = {k, i}));
        add(b, I(.op = SGX535_FS_IF, .src = {c}));
        add(b, I(.op = SGX535_FS_CONTINUE));
        add(b, I(.op = SGX535_FS_ENDIF));
        add(b,
            I(.op = SGX535_FS_KILL, .src = {add(b, I(.op = SGX535_FS_CONST, .imm = 0x3f800000u))}));
        add(b, I(.op = SGX535_FS_ENDLOOP));
        outputs(b, add(b, I(.op = SGX535_FS_CONST)), j, k, add(b, I(.op = SGX535_FS_CONST)));
        CHECK(run("loop-discard", b->ir, b->n, &key, 16, seed));
    }
    free(b);
}

/* A VAR or an output first touched inside a loop, after a body value
 * whose temporary is free again, must not take that temporary (the value's instruction writes it
 * again in the next round); a loop with more breaks to its exit than any fixed fixup list holds. */
static void loop_registers(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    uint16_t x, n, i, t, u, acc;
    CHECK(b != NULL);
    if (!b)
        return;
    /* acc = u in the first round, acc + u after: acc is live across the back edge */
    for (unsigned output = 0; output < 2; output++) {
        b->n = 0;
        x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
        n = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
        add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {constf(b, 0.0f)}));
        add(b, I(.op = SGX535_FS_LOOP));
        i = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
        /* at least one round: acc is written before it is read */
        add(b, I(.op = SGX535_FS_IF,
                 .src = {op2(b, SGX535_FS_SGE, i, op2(b, SGX535_FS_ADD, n, constf(b, 1.0f)))}));
        add(b, I(.op = SGX535_FS_BREAK));
        add(b, I(.op = SGX535_FS_ENDIF));
        t = op2(b, SGX535_FS_MUL, x, x);
        u = op2(b, SGX535_FS_ADD, t, constf(b, 0.5f));
        add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SLT, i, constf(b, 0.5f))}));
        add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {u}));
        /* the colour's green, written in the first round only, straight from U: its temporary
         * would be T's, which the next round writes again */
        if (output)
            add(b, I(.op = SGX535_FS_OUTPUT, .index = 1, .src = {u}));
        add(b, I(.op = SGX535_FS_ELSE));
        acc = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
        add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {op2(b, SGX535_FS_ADD, acc, u)}));
        add(b, I(.op = SGX535_FS_ENDIF));
        add(b, I(.op = SGX535_FS_STORE, .index = 0,
                 .src = {op2(b, SGX535_FS_ADD, i, constf(b, 1.0f))}));
        add(b, I(.op = SGX535_FS_ENDLOOP));
        acc = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
        add(b, I(.op = SGX535_FS_OUTPUT, .index = 0,
                 .src = {op1(b, SGX535_FS_FRACT, op2(b, SGX535_FS_MUL, acc, constf(b, 0.125f)))}));
        if (!output)
            add(b, I(.op = SGX535_FS_OUTPUT, .index = 1, .src = {constf(b, 0.25f)}));
        add(b, I(.op = SGX535_FS_OUTPUT, .index = 2, .src = {constf(b, 0.5f)}));
        add(b, I(.op = SGX535_FS_OUTPUT, .index = 3, .src = {constf(b, 1.0f)}));
        CHECK(run(output ? "loop output register" : "loop VAR register", b->ir, b->n, &key, 64,
                  seed));
    }
    /* seventeen breaks to one exit, each on its own uniform bound */
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {constf(b, 0.0f)}));
    add(b, I(.op = SGX535_FS_LOOP));
    i = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
    for (uint16_t k = 0; k < 17; k++) {
        add(b, I(.op = SGX535_FS_IF,
                 .src = {op2(b, SGX535_FS_SGE, i,
                             op2(b, SGX535_FS_ADD, add(b, I(.op = SGX535_FS_UNIFORM, .index = k)),
                                 constf(b, 4.0f)))}));
        add(b, I(.op = SGX535_FS_BREAK));
        add(b, I(.op = SGX535_FS_ENDIF));
    }
    add(b,
        I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_ADD, i, constf(b, 1.0f))}));
    add(b, I(.op = SGX535_FS_ENDLOOP));
    i = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
    outputs(b, op2(b, SGX535_FS_MUL, i, constf(b, 1.0f / 16.0f)), op1(b, SGX535_FS_FRACT, x),
            constf(b, 0.5f), constf(b, 1.0f));
    CHECK(run("loop of 17 breaks", b->ir, b->n, &key, 64, seed));
    free(b);
}

/* The truncation witness (key witness) never costs a body its compile: in uniform flow a body
 * takes it when its first form fits with the witness's words (SGX535_FS_OPTIONAL_CONSTANTS), and
 * otherwise compiles exactly as without it, unwitnessed; a per-pixel body never takes it
 * (docs/internals/compiler/index.md#truncation-reports). A loop to a uniform bound, then more and
 * more literal constants, across the limit. */
static bool has_witness(const struct sgx535_fs_program *p)
{
    for (uint32_t c = 0; c < p->constant_count; c++)
        if (p->constant[c].kind == SGX535_FS_CONSTANT_WITNESS)
            return true;
    return false;
}
static void witness_fallbacks(void)
{
    static struct sgx535_fs_program with, without;
    struct builder *b = calloc(1, sizeof(*b));
    bool took = false, dropped = false, varied = false;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned literals = 0; literals < 80; literals++)
        for (unsigned varying = 0; varying < 2; varying++) {
            struct sgx535_fs_key key = key4();
            b->n = 0;
            uint16_t bound = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
            add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {constf(b, 0.0f)}));
            add(b, I(.op = SGX535_FS_LOOP, .imm = varying));
            uint16_t count = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
            add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, count, bound)}));
            add(b, I(.op = SGX535_FS_BREAK));
            add(b, I(.op = SGX535_FS_ENDIF));
            add(b, I(.op = SGX535_FS_STORE, .index = 0,
                     .src = {op2(b, SGX535_FS_ADD, count, constf(b, 1.0f))}));
            add(b, I(.op = SGX535_FS_ENDLOOP));
            uint16_t acc = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
            for (unsigned k = 0; k < literals; k++)
                acc = op2(b, SGX535_FS_ADD, acc, constf(b, 1.0f / 3.0f + (float)k * 0.01171875f));
            outputs(b, op1(b, SGX535_FS_FRACT, acc), constf(b, 0.5f), constf(b, 0.25f),
                    constf(b, 1.0f));
            key.witness = 0;
            const enum sgx535_fs_status base = sgx535_fs_compile(b->ir, b->n, &key, &without);
            key.witness = 1;
            CHECK(sgx535_fs_compile(b->ir, b->n, &key, &with) == base);
            if (base != SGX535_FS_OK)
                continue;
            CHECK(!without.unwitnessed && !has_witness(&without));
            CHECK(has_witness(&with) == !with.unwitnessed);
            CHECK(!!with.per_instance == !!varying);
            if (varying)
                CHECK(with.unwitnessed);
            if (with.unwitnessed) {
                CHECK(with.instruction_count == without.instruction_count &&
                      !memcmp(with.words, without.words, 8u * with.instruction_count) &&
                      with.constant_count == without.constant_count &&
                      !memcmp(with.constant, without.constant,
                              with.constant_count * sizeof(with.constant[0])));
                dropped |= !varying, varied |= !!varying;
            } else {
                CHECK(with.constant_count <= SGX535_FS_OPTIONAL_CONSTANTS);
                took = true;
            }
        }
    CHECK(took && dropped && varied);
    free(b);
}

/* Constant-colour blending over a body whose constants fill SA 0-63 (sop2wm
 * reads no higher SA word): the blend colour's word past them reaches the blend through a
 * temporary; GL within 1/255. (A visibility program takes the same word through the same
 * blend.) */
static void blend_color_high(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    const uint32_t nofeedback[2] = {0, 0};
    uint16_t zero, sum;
    CHECK(b != NULL);
    if (!b)
        return;
    b->n = 0;
    for (unsigned c = 0; c < 4; c++)
        add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)c));
    /* uniform 5 is the run's depth, 0: seventy literals that add nothing */
    zero = add(b, I(.op = SGX535_FS_UNIFORM, .index = 5));
    sum = 0;
    for (unsigned k = 0; k < 70; k++)
        sum = op2(b, SGX535_FS_ADD, sum, op2(b, SGX535_FS_MUL, zero, constf(b, 1.5f + (float)k)));
    outputs(b, sum, 1, 2, 3);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    CHECK(body.constant_count >= 64);
    {
        const struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                 .colormask = 15,
                                                 .blend = 1,
                                                 .rgb_src = SGX535_FS_CONSTANT_COLOR,
                                                 .rgb_dst = SGX535_FS_ONE_MINUS_CONSTANT_COLOR,
                                                 .alpha_src = SGX535_FS_CONSTANT_ALPHA,
                                                 .alpha_dst = SGX535_FS_ONE_MINUS_CONSTANT_ALPHA};
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK);
        for (unsigned r = 0; r < 8; r++) {
            unsigned char sb[4], db[4], kb[4];
            double sv[4], dv[4], kv[4];
            float src[4], z;
            uint32_t got = 0;
            bool gone = false;
            for (unsigned c = 0; c < 4; c++) {
                sb[c] = (unsigned char)rnd(seed), db[c] = (unsigned char)rnd(seed);
                kb[c] = (unsigned char)rnd(seed);
                src[c] = (float)sb[c] / 255.0f;
                sv[c] = sb[c] / 255.0, dv[c] = db[c] / 255.0, kv[c] = kb[c] / 255.0;
            }
            CHECK(epilogue_run(src, bgra(db), bgra(kb), nofeedback, 0, 0, &got, &gone, &z));
            for (unsigned c = 0; c < 4; c++) {
                const double f = c == 3 ? kv[3] : kv[c];
                const double want = sv[c] * f + dv[c] * (1.0 - f);
                const int byte = (int)(got >> (8u * (unsigned)"\2\1\0\3"[c]) & 0xffu);
                CHECK(fabs(byte - want * 255.0) <= 1.5);
            }
        }
    }
    free(b);
}

/* A wide TEMP value stays live across another sample and its scratch writes.
 * Direct gamma also occupies two PA words before the adjacent direct read. */
static void sample_lifetime(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    uint16_t x, y, v, gamma, adjacent, wide, r, other, a, g, direct_r, direct_g;
    unsigned samples = 0;

    CHECK(b != NULL);
    if (!b)
        return;
    key.sampler[0].result = SGX535_FS_RESULT_U16X4;
    key.sampler[1].result = SGX535_FS_RESULT_F16X4;
    x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
    y = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1));
    v = op2(b, SGX535_FS_MUL, x, y);
    gamma = add(b, I(.op = SGX535_FS_TEX, .index = 0, .dim = 2, .src = {x, y}));
    adjacent = add(b, I(.op = SGX535_FS_TEX, .index = 3, .dim = 2, .src = {x, y}));
    wide = add(b, I(.op = SGX535_FS_TEX, .index = 1, .dim = 2, .src = {x, v}));
    r = add(b, I(.op = SGX535_FS_TEXC, .comp = 0, .src = {wide}));
    other = add(b, I(.op = SGX535_FS_TEX, .index = 2, .dim = 2, .src = {v, y}));
    a = add(b, I(.op = SGX535_FS_TEXC, .comp = 3, .src = {wide}));
    g = add(b, I(.op = SGX535_FS_TEXC, .comp = 1, .src = {other}));
    direct_r = add(b, I(.op = SGX535_FS_TEXC, .comp = 0, .src = {gamma}));
    direct_g = add(b, I(.op = SGX535_FS_TEXC, .comp = 1, .src = {adjacent}));
    outputs(b, r, op2(b, SGX535_FS_MUL, a, g), direct_r, direct_g);

    CHECK(run("wide sample lifetime", b->ir, b->n, &key, 32, seed));
    CHECK(body.iteration_count == 3 && body.iteration[1].sampler == 0 &&
          body.iteration[1].dwords == 2 && body.iteration[2].sampler == 3 &&
          body.iteration[2].dwords == 1 && body.iteration[2].pa == body.iteration[1].pa + 2u);
    for (unsigned i = 0; i < body.instruction_count; i++)
        samples += body.words[2u * i + 1u] >> 27 == 28u; /* SMP */
    CHECK(samples == 3); /* two F16 planes and the independent one-word read */

    /* a gamma read's dependent form takes no filtering in USE */
    key.sampler[1].result = SGX535_FS_RESULT_U16X4;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    key.sampler[1].linear = 1;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED);
    CHECK(body.failed_at == wide && body.reason &&
          !strncmp(body.reason, "USE's filter or a compare of a gamma result", 43));
    free(b);
}

/* The pixel PDS takes twelve iterations and 24 outputs. A program with more to issue leaves reads to
 * the USE until it fits and gives the same values; a discard, or key zabs, keeps an issue for the
 * link's ZABS, without which a full body has no visibility test. */
static void iteration_limit(unsigned *seed)
{
    static const struct sgx535_fs_epilogue_key tested = {
        .target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15, .alpha_test = 1};
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    if (!b)
        return;
    /* SLOTS varyings, each read READS times; the first USED ones by the USE too */
    for (unsigned slots = 1; slots <= SGX535_FS_MAX_VARYINGS; slots++)
        for (unsigned reads = 1; reads <= 12u; reads += reads < 3u ? 1u : 9u)
            for (unsigned form = 0; form < 12u; form++) {
                const unsigned used = form % 3u == 0 ? 0u : form % 3u == 1 ? slots / 2u : slots;
                const bool position = form / 3u & 1u, kill = form / 6u & 1u;
                struct sgx535_fs_key key = key4();
                uint16_t sum[4], last = 0;
                b->n = 0;
                for (unsigned c = 0; c < 4; c++)
                    sum[c] = position ? add(b, I(.op = SGX535_FS_SYSTEM, .index = (uint16_t)c))
                                      : add(b, I(.op = SGX535_FS_CONST, .imm = 0x3e000000u + c));
                for (unsigned v = 0; v < slots; v++) {
                    key.varying[v] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 4, 0};
                    uint16_t in[4];
                    for (unsigned c = 0; c < 4; c++)
                        in[c] = add(
                            b, I(.op = SGX535_FS_INPUT, .index = (uint16_t)v, .comp = (uint8_t)c));
                    for (unsigned r = 0; r < reads; r++) {
                        const uint16_t t =
                            add(b, I(.op = SGX535_FS_TEX, .index = (uint16_t)(r % 4u), .dim = 2,
                                     .src = {in[0], in[1]}));
                        const unsigned c = (v + r) % 4u;
                        last = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)c, .src = {t}));
                        sum[c] = op2(b, SGX535_FS_ADD, sum[c], last);
                    }
                    if (v < used)
                        sum[v % 4u] = op2(b, SGX535_FS_ADD, sum[v % 4u], in[2]);
                }
                if (kill)
                    add(b, I(.op = SGX535_FS_KILL, .src = {op2(b, SGX535_FS_SLT, last, sum[0])}));
                outputs(b, sum[0], sum[1], sum[2], sum[3]);
                for (key.zabs = 0; key.zabs < 2u; key.zabs++) {
                    const uint32_t others = used + position, all = slots * reads,
                                   room = 12u - (kill || key.zabs);
                    CHECK(run("iteration limit", b->ir, b->n, &key, 4, seed));
                    uint32_t direct = 0;
                    for (uint32_t i = 0; i < body.iteration_count; i++)
                        direct += body.iteration[i].texture;
                    /* a program that fits keeps every direct read, another one fills the PDS */
                    const bool fits = sgx535_fs_issues_fit(others + all + (kill || key.zabs), all);
                    CHECK(fits ? direct == all : direct < all);
                    CHECK(sgx535_fs_issues_fit(body.iteration_count + (kill || key.zabs), direct));
                    CHECK(fits || body.iteration_count == room || slots + position < room);
                    CHECK((sgx535_fs_link(&body, &tested, &variant) == SGX535_FS_OK) ==
                          (key.zabs || kill || sgx535_fs_zabs_fits(&body)));
                }
            }
    /* A gamma read keeps its place longest, whether the USE has a form for it or not: slot 0 makes
     * it, slot 1 the other ones, and both are read by the USE. */
    for (unsigned n = 0; n < 16u; n++) {
        const unsigned other = 7u + n / 2u;
        struct sgx535_fs_key key = key4();
        uint16_t in[2][2], sum[4];
        key.sampler[0].result = SGX535_FS_RESULT_U16X4;
        key.sampler[0].storage = SGX535_FS_RESULT_U8X4;
        key.sampler[0].decode = n & 1u ? SGX535_FS_DECODE_NONE : SGX535_FS_DECODE_DEPENDENT;
        b->n = 0;
        for (unsigned v = 0; v < 4; v++)
            in[v / 2u][v & 1u] = add(b, I(.op = SGX535_FS_INPUT, .index = (uint16_t)(v / 2u),
                                          .comp = (uint8_t)(v & 1u)));
        for (unsigned c = 0; c < 4; c++)
            sum[c] = in[c / 2u][c & 1u];
        for (unsigned r = 0; r < other + 1u; r++) {
            const uint16_t *at = in[r ? 1 : 0],
                           t = add(b, I(.op = SGX535_FS_TEX, .index = r ? 1u : 0u, .dim = 2,
                                        .src = {at[0], at[1]}));
            sum[r % 4u] = op2(b, SGX535_FS_ADD, sum[r % 4u],
                              add(b, I(.op = SGX535_FS_TEXC, .comp = 1, .src = {t})));
        }
        outputs(b, sum[0], sum[1], sum[2], sum[3]);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        CHECK(body.iteration_count == (other < 9u ? other + 3u : 12u) &&
              body.iteration[2].texture && body.iteration[2].sampler == 0 &&
              body.iteration[2].dwords == 2u);
    }
    free(b);
}

static void constant_liveness(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    for (uint32_t i = 1; i <= SGX535_FS_MAX_CONSTANTS * 2u; i++)
        add(b, I(.op = SGX535_FS_CONST, .imm = i));
    uint16_t u = add(b, I(.op = SGX535_FS_UNIFORM, .index = 0));
    outputs(b, u, u, u, u);
    CHECK(run("dead address literals", b->ir, b->n, &key, 16, seed));
    CHECK(body.constant_count == 2 && body.constant[1].kind == SGX535_FS_CONSTANT_UNIFORM);

    /* unread uniforms of each kind and texture sizes, more than SA holds */
    b->n = 0;
    for (uint32_t i = 1; i <= SGX535_FS_MAX_CONSTANTS; i++)
        add(b,
            I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(i % 64u), .comp = (uint8_t)(i / 64u)));
    for (uint32_t i = 0; i < 2u; i++)
        add(b, I(.op = SGX535_FS_TEXSIZE, .comp = (uint8_t)i));
    u = add(b, I(.op = SGX535_FS_UNIFORM, .index = 0));
    outputs(b, u, u, u, u);
    CHECK(run("dead uniforms and texture sizes", b->ir, b->n, &key, 16, seed));
    CHECK(body.constant_count == 2 && body.constant[1].kind == SGX535_FS_CONSTANT_UNIFORM &&
          body.constant[1].value == 0);

    b->n = 0;
    uint16_t live = constf(b, 0.375f);
    for (uint32_t i = 1; i <= SGX535_FS_MAX_CONSTANTS; i++)
        add(b, I(.op = SGX535_FS_CONST, .imm = i));
    outputs(b, live, live, live, live);
    CHECK(run("live literal across dead addresses", b->ir, b->n, &key, 16, seed));
    CHECK(body.constant_count == 2 && body.constant[1].kind == SGX535_FS_CONSTANT_LITERAL &&
          body.constant[1].value == sgx535_sim_bits(0.375f));

    b->n = 0;
    uint16_t sum = constf(b, 0);
    for (uint32_t i = 0; i < SGX535_FS_MAX_CONSTANTS; i++) {
        uint16_t value = constf(b, 2.0f + (float)i / 256.0f);
        sum = op2(b, SGX535_FS_ADD, sum, value);
    }
    outputs(b, sum, sum, sum, sum);
    sgx535_fs_no_spill = true;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_LIMIT && body.reason &&
          !strcmp(body.reason, "constants"));
    sgx535_fs_no_spill = false;
    free(b);
}

/* Two branches never share an instruction pair, in uniform and varying flow, at either parity
 * of the guard, and the program still computes. A discard links pcoeff before the body: where
 * two adjacent branches straddle a pair boundary in the body, the final words keep the body's
 * parity (a nop after pcoeff), and the linked program computes and discards as the IR does. */
static void varying_branch_pairs(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    bool padded[2] = {false, false}, straddled = false, kept = false;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned extra = 0; extra < 4; extra++)
        for (unsigned varying = 0; varying < 2; varying++) {
            const bool discard = extra >= 2;
            if (discard && varying) /* a varying loop never links feedback */
                continue;
            b->n = 0;
            uint16_t bound = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
            uint16_t zero = constf(b, 0), one = constf(b, 1), step = constf(b, 0.125f);
            add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {zero}));
            add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {step}));
            add(b, I(.op = SGX535_FS_LOOP, .imm = varying));
            uint16_t count = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
            uint16_t value = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
            if (extra & 1u)
                value = op2(b, SGX535_FS_ADD, value, step);
            uint16_t stop = op2(b, SGX535_FS_SGE, count, bound);
            add(b, I(.op = SGX535_FS_IF, .src = {stop}));
            add(b, I(.op = SGX535_FS_BREAK));
            add(b, I(.op = SGX535_FS_ENDIF));
            uint16_t body_test = op2(b, SGX535_FS_SLT, count, one);
            uint16_t update = op2(b, SGX535_FS_ADD, value, step);
            add(b, I(.op = SGX535_FS_STORE, .index = 1,
                     .src = {add(b, I(.op = SGX535_FS_SEL, .src = {body_test, update, value}))}));
            add(b,
                I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_ADD, count, one)}));
            add(b, I(.op = SGX535_FS_ENDLOOP));
            uint16_t result = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
            if (discard) {
                uint16_t edge = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
                add(b, I(.op = SGX535_FS_KILL, .src = {op2(b, SGX535_FS_SLT, edge, zero)}));
            }
            outputs(b, result, step, zero, one);
            CHECK(run("varying-branch-pairs", b->ir, b->n, &key, 32, seed));
            CHECK(!!body.per_instance == !!varying);
            for (uint32_t i = 0; i < body.instruction_count; i++)
                padded[varying] |= !body.words[2 * i] && (body.words[2 * i + 1] >> 27) == 31 &&
                                   (body.words[2 * i + 1] >> 6 & 7u) == 5;
            for (uint32_t i = 1; discard && i + 1 < body.instruction_count; i += 2)
                if (flow_branch(&body.words[2 * i]) && flow_branch(&body.words[2 * i + 2])) {
                    straddled = true;
                    /* pcoeff, the parity nop, then the body's words unchanged */
                    kept |= pcoeff_word(&variant.words[0]) && !variant.words[2] &&
                            (variant.words[3] >> 6 & 7u) == 5 &&
                            !memcmp(&variant.words[4], body.words,
                                    2u * body.instruction_count * sizeof(uint32_t));
                }
        }
    CHECK(padded[0] && padded[1] && straddled && kept);
    free(b);
}

/* Two varying loops in sequence compute, with a select between them and a compare and a
 * select after the last (per pixel: the operands are varyings; the host model runs one pixel's
 * semantics, the quad in lockstep). */
static void varying_loop_sequence(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    uint16_t bound = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
    uint16_t zero = constf(b, 0), one = constf(b, 1), step = constf(b, 0.125f);
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {zero}));
    add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {step}));
    uint16_t between = 0;
    for (unsigned loop = 0; loop < 2; loop++) {
        if (loop) {
            uint16_t x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
            uint16_t value = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
            between =
                add(b, I(.op = SGX535_FS_SEL, .src = {op2(b, SGX535_FS_SLT, x, value), one, step}));
            add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {zero}));
        }
        add(b, I(.op = SGX535_FS_LOOP, .imm = 1));
        uint16_t count = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
        uint16_t value = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
        add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, count, bound)}));
        add(b, I(.op = SGX535_FS_BREAK));
        add(b, I(.op = SGX535_FS_ENDIF));
        add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {op2(b, SGX535_FS_ADD, value, step)}));
        add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_ADD, count, one)}));
        add(b, I(.op = SGX535_FS_ENDLOOP));
    }
    uint16_t result = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
    uint16_t y = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1));
    uint16_t hit = op2(b, SGX535_FS_SGE, result, y);
    /* a row of predicated moves elsewhere (plan_row); here a movc and the copy of its negated arm */
    uint16_t pick = add(b, I(.op = SGX535_FS_SEL, .mod = {0, 0, SGX535_USE_NEG},
                             .src = {hit, op2(b, SGX535_FS_MUL, y, step), one}));
    outputs(b, result, hit, pick, between);
    CHECK(run("varying-loop-sequence", b->ir, b->n, &key, 32, seed));
    CHECK(body.per_instance &&
          printed(&body, "p0 ", NULL, NULL) == printed(&body, "p0 br", NULL, NULL));
    free(b);
}

/* A varying loop nested in another, with a continue and a second break in
 * ifs (EMGD's nested and mixed forms), computes per lane, and so does either of
 * the two as a uniform loop; a quad effect inside stays refused. */
static void varying_nested_flow(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    uint16_t bound = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
    uint16_t zero = constf(b, 0), one = constf(b, 1), three = constf(b, 3),
             step = constf(b, 0.125f);
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {zero}));
    add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {step}));
    uint16_t outer = add(b, I(.op = SGX535_FS_LOOP, .imm = 1));
    uint16_t i = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
    add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, i, bound)}));
    add(b, I(.op = SGX535_FS_BREAK));
    add(b, I(.op = SGX535_FS_ENDIF));
    add(b, I(.op = SGX535_FS_STORE, .index = 2, .src = {zero}));
    uint16_t inner = add(b, I(.op = SGX535_FS_LOOP, .imm = 1));
    uint16_t j = add(b, I(.op = SGX535_FS_LOAD, .index = 2));
    add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, j, bound)}));
    add(b, I(.op = SGX535_FS_BREAK));
    add(b, I(.op = SGX535_FS_ENDIF));
    add(b, I(.op = SGX535_FS_STORE, .index = 2, .src = {op2(b, SGX535_FS_ADD, j, one)}));
    add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SEQ, j, one)}));
    add(b, I(.op = SGX535_FS_CONTINUE));
    add(b, I(.op = SGX535_FS_ENDIF));
    add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SEQ, j, three)}));
    add(b, I(.op = SGX535_FS_BREAK));
    add(b, I(.op = SGX535_FS_ENDIF));
    uint16_t value = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
    uint16_t update = op2(b, SGX535_FS_ADD, value, step);
    add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {update}));
    add(b, I(.op = SGX535_FS_ENDLOOP));
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_ADD, i, one)}));
    add(b, I(.op = SGX535_FS_ENDLOOP));
    uint16_t result = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
    outputs(b, result, step, zero, one);
    for (unsigned uniform = 0; uniform < 3; uniform++) {
        b->ir[outer].imm = uniform != 1, b->ir[inner].imm = uniform != 2;
        CHECK(run("varying-nested-flow", b->ir, b->n, &key, 32, seed));
        CHECK(body.per_instance);
        for (uint32_t k = 0; k < body.instruction_count; k++)
            if ((body.words[2 * k + 1] >> 27) == 31)
                CHECK(!(body.words[2 * k + 1] & (UINT32_C(1) << 23))); /* no SYNCEND */
    }
    b->ir[update].op = SGX535_FS_DDX;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED);
    free(b);
}

/* Compares and a select after a nested varying loop and after an outer guard's ENDIF, on
 * varyings: the words up to the last loop's end and the loop cap are the compare-free twin's, and
 * no branch and no predicate follows there (one pixel's semantics; the host model runs the quad in
 * lockstep). */
static void varying_post_loop_compare(unsigned *seed)
{
    static struct sgx535_fs_program twin;
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned guard = 0; guard < 2; guard++)
        for (unsigned compares = 0; compares < 2; compares++) {
            b->n = 0;
            uint16_t bound = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
            uint16_t zero = constf(b, 0), one = constf(b, 1), step = constf(b, 0.125f);
            add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {zero}));
            add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {step}));
            if (guard)
                add(b,
                    I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SLT, zero, bound)}, .imm = 1));
            add(b, I(.op = SGX535_FS_LOOP, .imm = 1));
            uint16_t i = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
            add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, i, bound)}));
            add(b, I(.op = SGX535_FS_BREAK));
            add(b, I(.op = SGX535_FS_ENDIF));
            if (!guard) {
                add(b, I(.op = SGX535_FS_STORE, .index = 2, .src = {zero}));
                add(b, I(.op = SGX535_FS_LOOP, .imm = 1));
                uint16_t j = add(b, I(.op = SGX535_FS_LOAD, .index = 2));
                add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, j, bound)}));
                add(b, I(.op = SGX535_FS_BREAK));
                add(b, I(.op = SGX535_FS_ENDIF));
                add(b,
                    I(.op = SGX535_FS_STORE, .index = 2, .src = {op2(b, SGX535_FS_ADD, j, one)}));
            }
            uint16_t value = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
            add(b,
                I(.op = SGX535_FS_STORE, .index = 1, .src = {op2(b, SGX535_FS_ADD, value, step)}));
            if (!guard)
                add(b, I(.op = SGX535_FS_ENDLOOP));
            add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_ADD, i, one)}));
            add(b, I(.op = SGX535_FS_ENDLOOP));
            if (guard)
                add(b, I(.op = SGX535_FS_ENDIF));
            uint16_t result = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
            uint16_t x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
            uint16_t y = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1));
            if (!compares) {
                outputs(b, result, x, y, one);
                CHECK(run("varying-post-loop-twin", b->ir, b->n, &key, 32, seed));
                CHECK(body.per_instance);
                twin = body;
                continue;
            }
            uint16_t lt = op2(b, SGX535_FS_SLT, result, x), ge = op2(b, SGX535_FS_SGE, y, result);
            uint16_t eq = op2(b, SGX535_FS_SEQ, result, x), ne = op2(b, SGX535_FS_SNE, lt, ge);
            uint16_t pick = add(b, I(.op = SGX535_FS_SEL, .src = {ne, result, y}));
            outputs(b, pick, op2(b, SGX535_FS_ADD, lt, eq), ge, ne);
            CHECK(run("varying-post-loop-compare", b->ir, b->n, &key, 32, seed));
            CHECK(body.per_instance);
            uint32_t end = 0, moves = 0;
            for (uint32_t k = 0; k < body.instruction_count; k++)
                if (use_branch(&body.words[2 * k]) && (body.words[2 * k] & 0x800u))
                    end = k + 1; /* past the last backward branch */
            for (uint32_t k = end; k < body.instruction_count; k++) {
                char text[160];
                CHECK(
                    sgx535_sim_text(body.words[2 * k], body.words[2 * k + 1], text, sizeof(text)));
                CHECK((body.words[2 * k + 1] >> 27) != 31); /* no branch after the loops */
                CHECK(!strstr(text, "p0"));                 /* nor a predicate */
                moves += !strncmp(text, "movc", 4);
            }
            /* four compares and the select */
            CHECK(end && moves == 5);
            CHECK(twin.instruction_count >= end &&
                  !memcmp(twin.words, body.words, 2u * end * sizeof(uint32_t)));
            for (uint32_t c = 1; c < body.constant_count; c++)
                if (body.constant[c].kind == SGX535_FS_CONSTANT_LOOP_CAP)
                    CHECK(c < twin.constant_count &&
                          twin.constant[c].kind == SGX535_FS_CONSTANT_LOOP_CAP &&
                          twin.constant[c].value == body.constant[c].value);
        }
    free(b);
}

/* The outer guard skips the loops in some scalar instances. */
static void varying_outer_guard(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    uint16_t x = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
    uint16_t zero = constf(b, 0), one = constf(b, 1), two = constf(b, 2);
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {zero}));
    add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {zero}));
    uint16_t condition = op2(b, SGX535_FS_SLT, zero, x);
    uint16_t guard = add(b, I(.op = SGX535_FS_IF, .src = {condition}, .imm = 1));
    uint16_t loop = add(b, I(.op = SGX535_FS_LOOP, .imm = 1));
    uint16_t count = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
    add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, count, two)}));
    add(b, I(.op = SGX535_FS_BREAK));
    add(b, I(.op = SGX535_FS_ENDIF));
    uint16_t value = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
    add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {op2(b, SGX535_FS_ADD, value, one)}));
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_ADD, count, one)}));
    add(b, I(.op = SGX535_FS_ENDLOOP));
    add(b, I(.op = SGX535_FS_ENDIF));
    uint16_t result = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
    const uint32_t loops = b->n;
    outputs(b, result, zero, one, one);
    CHECK(run("varying-outer-guard", b->ir, b->n, &key, 32, seed));
    CHECK(body.per_instance && body.outer_guard);
    /* no second phase: the stencil workaround and an alpha test are refused; a blend stays */
    struct sgx535_fs_epilogue_key link = {.colormask = 15};
    CHECK(sgx535_fs_link(&body, &link, &variant) == SGX535_FS_OK && !variant.phase2);
    link.stencil_pt = 1;
    CHECK(sgx535_fs_link(&body, &link, &variant) == SGX535_FS_ERR_UNSUPPORTED && variant.reason &&
          !strcmp(variant.reason, "a second phase behind a guard round per-pixel loops"));
    link.stencil_pt = 0;
    link.blend = 1, link.rgb_src = link.rgb_dst = link.alpha_src = link.alpha_dst = SGX535_FS_ONE;
    CHECK(sgx535_fs_link(&body, &link, &variant) == SGX535_FS_OK && !variant.phase2 &&
          variant.pass_type);
    link.alpha_test = 1;
    CHECK(sgx535_fs_link(&body, &link, &variant) == SGX535_FS_ERR_UNSUPPORTED && variant.reason);
    /* nor behind a discard or a written depth */
    const uint32_t plain = b->n;
    add(b, I(.op = SGX535_FS_KILL, .src = {op2(b, SGX535_FS_SLT, result, one)}));
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED);
    b->n = plain;
    add(b, I(.op = SGX535_FS_OUTPUT, .index = SGX535_FS_DEPTH, .src = {result}));
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED);
    b->n = plain;
    /* nor beside a fetch */
    b->n = loops;
    const uint16_t word = add(b, I(.op = SGX535_FS_FETCH, .imm = 1, .src = {result}));
    outputs(b, add(b, I(.op = SGX535_FS_FETCHC, .src = {word})), zero, one, one);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED &&
          !strcmp(body.reason, "varying loop guard beside a memory fetch"));
    b->n = loops;
    outputs(b, result, zero, one, one);
    b->ir[guard].imm = 0;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED);
    b->ir[guard].imm = 1;
    b->ir[loop].imm = 0;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED);
    free(b);
}

/* What a pixel of varying_epilogues does beside its colour: a discard in the loop's rounds, and one
 * decided ahead of the loop, whose verdict stands in p1 through it. */
enum { LOOP_KILLS = 1, FIRST_KILLS = 2, WRITES_DEPTH = 4, EFFECTS = 8 };

/* The colour is the sum of a loop with a per-pixel exit, or the same value from a varying. */
static void epilogue_loop(struct builder *b, bool straight, unsigned effects)
{
    b->n = 0;
    uint16_t red, green = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1)),
                  blue = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 2)),
                  alpha = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 3)), verdict = 0;
    if (effects & FIRST_KILLS)
        verdict = op2(b, SGX535_FS_SGE, green, constf(b, 0.75f));
    if (straight) {
        red = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0));
        if (effects & LOOP_KILLS)
            add(b, I(.op = SGX535_FS_KILL, .src = {op2(b, SGX535_FS_SGE, red, constf(b, 0.5f))}));
    } else {
        uint16_t bound = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
        uint16_t zero = constf(b, 0), one = constf(b, 1), step = constf(b, 0.125f);
        add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {zero}));
        add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {zero}));
        add(b, I(.op = SGX535_FS_LOOP, .imm = 1));
        uint16_t count = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
        add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, count, bound)}));
        add(b, I(.op = SGX535_FS_BREAK));
        add(b, I(.op = SGX535_FS_ENDIF));
        uint16_t sum = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
        /* the fourth round's */
        if (effects & LOOP_KILLS)
            add(b, I(.op = SGX535_FS_KILL, .src = {op2(b, SGX535_FS_SEQ, sum, constf(b, 0.375f))}));
        add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {op2(b, SGX535_FS_ADD, sum, step)}));
        add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_ADD, count, one)}));
        add(b, I(.op = SGX535_FS_ENDLOOP));
        red = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
    }
    outputs(b, red, green, blue, alpha);
    if (effects & WRITES_DEPTH)
        add(b, I(.op = SGX535_FS_OUTPUT, .index = SGX535_FS_DEPTH, .src = {red}));
    if (effects & FIRST_KILLS)
        add(b, I(.op = SGX535_FS_KILL, .src = {verdict}));
}

/* Every epilogue follows a loop with a per-pixel exit: blends and logic ops, the tests that hand a
 * verdict back, a discard and a written depth. The linked program writes, discards and hands back
 * what a straight-line one does that takes the loop's result from a varying, for any count of
 * rounds (the model takes per-pixel flow only where its four lanes agree: they hold one pixel). */
static void varying_epilogues(unsigned *seed)
{
    enum { NO_TEST, ALPHA, STENCIL, ALPHA_TRANSLUCENT, TESTS };
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program form[EFFECTS][2];
    const struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned e = 0; e < EFFECTS; e++)
        for (unsigned straight = 0; straight < 2; straight++) {
            epilogue_loop(b, straight, e);
            CHECK(sgx535_fs_compile(b->ir, b->n, &key, &form[e][straight]) == SGX535_FS_OK);
            CHECK(form[e][straight].per_instance == !straight);
            CHECK(form[e][straight].kill_pred == ((e & (LOOP_KILLS | FIRST_KILLS)) == FIRST_KILLS ||
                                                  (straight && (e & 3u) == LOOP_KILLS)));
        }
    free(b);
    /* every factor of the source beside every one of the target, then every logic op */
    const unsigned to = SGX535_FS_SRC_ALPHA_SATURATE; /* a factor of the source alone */
    const unsigned modes = (to + 1u) * to + 16u;
    for (unsigned at = 0; at < modes * TESTS * EFFECTS; at++) {
        const unsigned mode = at % modes, test = at / modes % TESTS, e = at / modes / TESTS;
        struct sgx535_fs_epilogue_key ep = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                            .colormask = mode % 4u ? 15 : 7,
                                            .alpha_test =
                                                test == ALPHA || test == ALPHA_TRANSLUCENT,
                                            .alpha_translucent = test == ALPHA_TRANSLUCENT,
                                            .stencil_pt = test == STENCIL};
        if (mode < (to + 1u) * to) {
            ep.blend = 1;
            ep.rgb_src = ep.alpha_src = (uint8_t)(mode / to);
            ep.rgb_dst = ep.alpha_dst = (uint8_t)(mode % to);
        } else
            ep.logic = 1, ep.logic_op = (uint8_t)(mode - (to + 1u) * to);
        const uint32_t constant = (uint32_t)rnd(seed) ^ (uint32_t)rnd(seed) << 16;
        const struct sgx535_fs_feedback feedback = {.depth_func = 7,
                                                    .depth_write = 1,
                                                    .stencil_func = 7,
                                                    .alpha_func = ep.alpha_test ? 4 : 7,
                                                    .alpha_ref = 128};
        uint32_t words[2];
        sgx535_fs_feedback_words(&feedback, words);
        for (unsigned rounds = 0; rounds < 6; rounds++) {
            struct inputs in = {.height = 64.0f};
            const uint32_t target = (uint32_t)rnd(seed) ^ (uint32_t)rnd(seed) << 16;
            struct {
                uint32_t colour, depth;
                bool discarded;
            } got[2] = {{0}};
            uint8_t pass[2] = {0};
            for (unsigned c = 1; c < 4; c++)
                in.varying[0][0][c] = (float)(rnd(seed) & 255) / 255.0f;
            in.varying[0][0][0] = (float)rounds;
            in.varying[0][1][0] = 0.125f * (float)rounds;
            for (unsigned p = 1; p < 4; p++)
                memcpy(in.varying[p], in.varying[0], sizeof(in.varying[p]));
            for (unsigned straight = 0; straight < 2; straight++) {
                static struct sgx535_sim sim;
                body = form[e][straight];
                CHECK(sgx535_fs_link(&body, &ep, &variant) == SGX535_FS_OK &&
                      variant.per_instance == (!straight && !variant.no_color) &&
                      variant.stencil_pt == (test == STENCIL && !e));
                pass[straight] = variant.pass_type;
                if (test != ALPHA_TRANSLUCENT)
                    CHECK((variant.phase2 != 0) == (!variant.no_color && (e || test != NO_TEST)));
                got[straight].colour = target;
                if (variant.no_color)
                    continue;
                load(&sim, &key, &in);
                for (uint32_t c = body.constant_count; c < variant.constant_count; c++) {
                    const struct sgx535_fs_constant *k = &variant.constant[c];
                    if (k->kind == SGX535_FS_CONSTANT_EPILOGUE)
                        sim.sa[c] =
                            k->value == SGX535_FS_BLEND_COLOR ? constant : words[k->value - 1u];
                }
                for (unsigned p = 0; p < 4; p++)
                    sim.pixel[p].o[0] = target;
                CHECK(run_variant(&sim));
                got[straight].discarded = sim.pixel[0].discarded;
                if (sim.pixel[0].discarded)
                    continue;
                got[straight].colour = sim.pixel[0].o[0];
                if (e & WRITES_DEPTH)
                    got[straight].depth = sgx535_sim_bits(sim.pixel[0].depth);
            }
            CHECK(got[0].colour == got[1].colour && got[0].depth == got[1].depth &&
                  got[0].discarded == got[1].discarded && pass[0] == pass[1]);
            const bool kills =
                (e & LOOP_KILLS && rounds > 3) || (e & FIRST_KILLS && in.varying[0][0][1] >= 0.75f);
            if (!variant.no_color && (!ep.alpha_test || kills))
                CHECK(got[0].discarded == kills);
        }
    }
}

/* A loop with a per-pixel exit and the read TEX at its value: inside each round, or BEHIND it. */
static void read_loop(struct builder *b, struct sgx535_fs_instruction tex, bool behind)
{
    b->n = 0;
    uint16_t bound = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
    uint16_t zero = constf(b, 0), one = constf(b, 1), step = constf(b, 0.125f);
    uint16_t x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
    uint16_t y = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1));
    uint16_t c[4], place[2];
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {zero}));
    add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {x}));
    add(b, I(.op = SGX535_FS_STORE, .index = 2, .src = {y}));
    add(b, I(.op = SGX535_FS_LOOP, .imm = 1));
    uint16_t count = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
    add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, count, bound)}));
    add(b, I(.op = SGX535_FS_BREAK));
    add(b, I(.op = SGX535_FS_ENDIF));
    for (unsigned k = 0; k < 2; k++) {
        place[k] = add(b, I(.op = SGX535_FS_LOAD, .index = (uint16_t)(1u + k)));
        c[k] = step;
    }
    /* the coordinates, then the LOD, the reference or a volume's third coordinate */
    tex.src[0] = place[0], tex.src[1] = place[1], tex.src[2] = tex.src[3] = one;
    if (!behind) {
        const uint16_t read = add(b, tex);
        for (unsigned k = 0; k < 2; k++)
            c[k] = tex.op == SGX535_FS_TEX
                       ? add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {read}))
                       : read;
    }
    for (unsigned k = 0; k < 2; k++)
        add(b, I(.op = SGX535_FS_STORE, .index = (uint16_t)(1u + k),
                 .src = {op2(b, SGX535_FS_ADD, place[k], c[k])}));
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_ADD, count, one)}));
    add(b, I(.op = SGX535_FS_ENDLOOP));
    for (unsigned k = 0; k < 2; k++)
        c[k] = tex.src[k] = add(b, I(.op = SGX535_FS_LOAD, .index = (uint16_t)(1u + k)));
    c[2] = zero, c[3] = one;
    if (behind) {
        const uint16_t read = add(b, tex);
        for (unsigned k = 0; k < 4; k++)
            c[k] = tex.op == SGX535_FS_TEX
                       ? add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {read}))
                       : read;
    }
    outputs(b, c[0], c[1], c[2], c[3]);
}

/* gl_FragCoord and gl_FrontFacing in the rounds of a per-pixel loop, each of which adds to the last,
 * and behind it. */
static void varying_system_values(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    for (uint16_t value = SGX535_FS_FRAG_X; value <= SGX535_FS_FRONT_FACING; value++)
        for (unsigned behind = 0; behind < 2; behind++) {
            read_loop(b, I(.op = SGX535_FS_SYSTEM, .index = value), behind);
            CHECK(run("varying-system-value", b->ir, b->n, &key, 32, seed));
            CHECK(body.per_instance && variant.per_instance && !body.uses_derivatives);
        }
    free(b);
}

/* Per-pixel flow takes a 2D read at an explicit LOD, inside a loop and behind it, as one SMP that
 * runs in every lane that comes to it, where the unit alone filters its texel, one dword of bytes.
 * The implicit read of a unit in key level0 is one at level 0. Flow takes no other read, no
 * gradient and no size query. */
static void varying_level_reads(unsigned *seed)
{
    static const char form[] = "varying loop read form";
    static const struct {
        const char *refusal; /* NULL: taken */
        struct sgx535_fs_sampler form;
    } forms[] = {
        {NULL, {.result = SGX535_FS_RESULT_U8X4}},
        {NULL, {.result = SGX535_FS_RESULT_U8}},
        {NULL, {.swizzle = {SGX535_FS_SWIZZLE_A, SGX535_FS_SWIZZLE_ONE}}},
        {form, {.result = SGX535_FS_RESULT_U88}},
        {form, {.result = SGX535_FS_RESULT_U16}},
        {form, {.result = SGX535_FS_RESULT_F32}},
        {form, {.result = SGX535_FS_RESULT_F16X4}},
        {form, {.result = SGX535_FS_RESULT_F32X4}},
        {form, {.result = SGX535_FS_RESULT_D24S8}},
        {form, {.result = SGX535_FS_RESULT_U16X4}},
        {NULL, {.wrap = {SGX535_FS_WRAP_REPEAT}}},
        {NULL, {.wrap = {0, SGX535_FS_WRAP_REPEAT}}},
        {NULL, {.wrap = {SGX535_FS_WRAP_MIRRORED}}},
        {form, {.wrap = {SGX535_FS_WRAP_BORDER, SGX535_FS_WRAP_BORDER}}},
        {form, {.linear = 1}},
        {form, {.linear = 1, .wrap = {SGX535_FS_WRAP_CLAMP, SGX535_FS_WRAP_CLAMP}}},
        /* one level under two filters is never level0: its LOD chooses the filter */
        {form, {.linear = 1, .depth_levels = 1, .depth_min_linear = 1}},
        {NULL, {.fractional_lod_clamp = 1}},
        {NULL, {.fractional_lod_clamp = 2}},
        {NULL, {.apron = SGX535_FS_APRON_BIAS}},
        {NULL,
         {.apron = SGX535_FS_APRON_COPY, .wrap = {SGX535_FS_WRAP_REPEAT, SGX535_FS_WRAP_REPEAT}}},
        {form, {.apron = SGX535_FS_APRON_CONTAINER}},
        {"a read choosing its stride level other than 2D, nearest, borderless and implicit, or "
         "in per-pixel flow",
         {.stride_levels = 3}},
        {"a stride chain read form", {.stride_levels = 3, .stride_mip_linear = 1}},
        {form, {.result = SGX535_FS_RESULT_U16X4, .decode = SGX535_FS_DECODE_DEPENDENT}},
        {form, {.result = SGX535_FS_RESULT_U16X4, .decode = SGX535_FS_DECODE_ALWAYS}},
    };
    static const struct sgx535_fs_instruction refused[] = {
        {.op = SGX535_FS_TEX, .dim = 2, .comp = SGX535_FS_TEX_IMPLICIT},
        {.op = SGX535_FS_TEX, .dim = 2, .comp = SGX535_FS_TEX_BIAS},
        {.op = SGX535_FS_TEX, .dim = 2, .comp = SGX535_FS_TEX_LOD, .imm = 1}, /* a compare */
        {.op = SGX535_FS_TEX, .dim = 3, .comp = SGX535_FS_TEX_IMPLICIT},
        {.op = SGX535_FS_TEX, .dim = 3, .comp = SGX535_FS_TEX_LOD},
        {.op = SGX535_FS_TEXSIZE},
        {.op = SGX535_FS_DDX},
        {.op = SGX535_FS_DDY},
    };
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned k = 0; k < 4; k++) {
        const bool behind = k & 1u, implicit = k >> 1;
        struct sgx535_fs_key key = key4();
        key.level0 = implicit;
        read_loop(b,
                  I(.op = SGX535_FS_TEX, .dim = 2,
                    .comp = implicit ? SGX535_FS_TEX_IMPLICIT : SGX535_FS_TEX_LOD),
                  behind);
        for (unsigned f = 0; f < sizeof(forms) / sizeof(*forms); f++) {
            key.sampler[0] = forms[f].form;
            texture_key = &key;
            if (forms[f].refusal) {
                CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED &&
                      !strcmp(body.reason, forms[f].refusal));
                continue;
            }
            CHECK(run("varying-level-read", b->ir, b->n, &key, 32, seed));
            CHECK(body.per_instance && variant.per_instance && !body.uses_derivatives);
            unsigned reads = 0;
            for (uint32_t i = 0; i < body.instruction_count; i++) {
                const uint32_t w1 = body.words[2 * i + 1];
                if (w1 >> 27 != 28) /* SMP */
                    continue;
                reads++;
                /* an explicit LOD; no predicate, no .skipinv, no SYNCSTART */
                CHECK((w1 >> 8 & 3u) == 2 && !(w1 >> 24 & 7u) && !(w1 >> 23 & 1u) &&
                      !(w1 >> 20 & 1u));
            }
            CHECK(reads == 1);
        }
        key.sampler[0] = forms[0].form;
        key.level0 = 2; /* another unit's */
        for (unsigned r = 0; r < sizeof(refused) / sizeof(*refused); r++) {
            read_loop(b, refused[r], behind);
            CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED &&
                  !strcmp(body.reason, "varying loop effect or flow"));
        }
    }
    free(b);
}

static void isolated_loop_program(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    uint16_t bound = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
    uint16_t zero = constf(b, 0), one = constf(b, 1), step = constf(b, 0.125f);
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {zero}));
    add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {step}));
    uint16_t loop = add(b, I(.op = SGX535_FS_LOOP, .imm = 1));
    uint16_t count = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
    uint16_t value = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
    uint16_t condition = op2(b, SGX535_FS_SGE, count, bound);
    uint16_t guard = add(b, I(.op = SGX535_FS_IF, .src = {condition}));
    add(b, I(.op = SGX535_FS_BREAK));
    uint16_t merge = add(b, I(.op = SGX535_FS_ENDIF));
    uint16_t update = op2(b, SGX535_FS_ADD, value, step);
    add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {update}));
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_ADD, count, one)}));
    add(b, I(.op = SGX535_FS_ENDLOOP));
    uint16_t result = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
    outputs(b, result, step, zero, one);
    CHECK(run("isolated-loop", b->ir, b->n, &key, 32, seed));
    CHECK(body.per_instance && variant.per_instance && !body.uses_derivatives);
    unsigned backward = 0;
    for (uint32_t i = 0; i < body.instruction_count; i++) {
        uint32_t w0 = body.words[2 * i], w1 = body.words[2 * i + 1];
        if ((w1 >> 27) == 31 && (w1 >> 20 & 3u) == 0 && (w1 >> 6 & 7u) == 1) {
            CHECK(!(w1 & (UINT32_C(1) << 23))); /* SYNCEND remains clear */
            backward += (w0 & 0x800u) != 0;
        } else if ((w1 >> 27) <= 9u)
            CHECK(!(w1 & (UINT32_C(1) << 23))); /* control producers do not skip */
    }
    CHECK(backward == 1);
    struct sgx535_fs_epilogue_key ep = {
        .target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15, .alpha_test = 1};
    CHECK(sgx535_fs_link(&body, &ep, &variant) == SGX535_FS_OK && variant.per_instance &&
          variant.phase2 && variant.pass_type == 4);
    for (unsigned form = 0; form < 4; form++) {
        /* the erratum's bit takes a per-pixel flow body as it takes any, quiet or not, and with a
         * face test */
        const struct sgx535_fs_epilogue_key pt = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                  .colormask = form & 1u ? 0 : 15,
                                                  .stencil_pt = 1,
                                                  .two_face = (uint8_t)(form >> 1)};
        CHECK(sgx535_fs_link(&body, &pt, &variant) == SGX535_FS_OK && variant.per_instance &&
              variant.phase2 && variant.stencil_pt && variant.two_face == pt.two_face &&
              variant.pass_type == (form & 1u ? 2 : 4));
    }
    {
        /* keep_tag on a mask 0 key of a per-pixel flow body: the tagged program is the mask 7
         * link's but for its write, and keeps the flow (the omitted task has none) */
        static struct sgx535_fs_variant tagged, shortcut, reference;
        struct sgx535_fs_epilogue_key mask0 = {.target = SGX535_FS_TARGET_B8G8R8A8},
                                      seven = {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 7};
        CHECK(sgx535_fs_link(&body, &mask0, &shortcut) == SGX535_FS_OK && shortcut.no_color &&
              !shortcut.instruction_count);
        mask0.keep_tag = 1;
        CHECK(sgx535_fs_link(&body, &mask0, &tagged) == SGX535_FS_OK);
        CHECK(sgx535_fs_link(&body, &seven, &reference) == SGX535_FS_OK);
        CHECK(tagged.per_instance && !tagged.no_color && !tagged.colormask &&
              tagged.pass_type == 0 && !tagged.phase2);
        CHECK(tagged.instruction_count == reference.instruction_count &&
              !memcmp(tagged.words, reference.words,
                      2u * (reference.instruction_count - 1u) * sizeof(uint32_t)));
        CHECK(tagged.words[2u * (tagged.instruction_count - 1u)] !=
                  reference.words[2u * (reference.instruction_count - 1u)] ||
              tagged.words[2u * (tagged.instruction_count - 1u) + 1u] !=
                  reference.words[2u * (reference.instruction_count - 1u) + 1u]);
    }
    b->ir[update].op = SGX535_FS_DDX;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED);
    /* A select in the body keeps its TEST with its moves. */
    b->ir[update].op = SGX535_FS_SGE;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK && body.per_instance);
    b->ir[update].op = SGX535_FS_ADD;
    b->ir[guard].op = SGX535_FS_LOOP;
    b->ir[merge].op = SGX535_FS_ENDLOOP;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK && body.per_instance);
    b->ir[guard].op = SGX535_FS_IF;
    b->ir[merge].op = SGX535_FS_ENDIF;
    const struct sgx535_fs_instruction saved = b->ir[result];
    b->ir[result] = I(.op = SGX535_FS_SEL, .src = {one, step, zero});
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK && body.per_instance);
    b->ir[result] = saved;
    b->ir[loop].imm = 0;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK && !body.per_instance);
    free(b);
    varying_branch_pairs(seed);
    varying_loop_sequence(seed);
    varying_nested_flow(seed);
    varying_outer_guard(seed);
    varying_epilogues(seed);
    varying_system_values(seed);
    varying_level_reads(seed);
    varying_post_loop_compare(seed);
}

/* The actual Render family builder against independent Src/Over equations.
 * Retain the backend's existing one-byte arithmetic bound; native X pixels
 * still use the unchanged rendercheck and quad-oracle acceptance. */
static float render_mask_alpha(unsigned mask, const float *at)
{
    float value[4];
    if (mask == SGX535_RENDER_MASK_A8)
        return (float)(texel(NULL, 1, 0, at, 2) & 0xffu) / 255.0f;
    if (mask == SGX535_RENDER_MASK_XRGB)
        return 1;
    stored(1, at, 2, value);
    return value[3];
}

/* KEY's composition as Src or premultiplied Over: the epilogue of its target. */
static struct sgx535_fs_epilogue_key render_epilogue(const struct sgx535_render_key *key)
{
    const bool over = key->op == SGX535_RENDER_OVER;
    return (struct sgx535_fs_epilogue_key){.target = key->target_opaque ? SGX535_FS_TARGET_RGB8
                                                                        : SGX535_FS_TARGET_B8G8R8A8,
                                           .colormask = 15,
                                           .blend = over,
                                           .rgb_src = over ? SGX535_FS_ONE : 0,
                                           .alpha_src = over ? SGX535_FS_ONE : 0,
                                           .rgb_dst = over ? SGX535_FS_ONE_MINUS_SRC_ALPHA : 0,
                                           .alpha_dst = over ? SGX535_FS_ONE_MINUS_SRC_ALPHA : 0};
}

static void render_family(unsigned *seed)
{
    static const float coordinate[] = {-1.25f, -0.001f, 0, .375f, .999f, 1, 2.25f};
    static const float solid[4] = {.125f, .25f, .375f, .5f};
    struct sgx535_render_ir ir, sentinel;
    struct sgx535_render_key key = {0};
    memset(&sentinel, 0xa5, sizeof(sentinel));
    ir = sentinel;
    key.op = 2;
    CHECK(sgx535_render_ir(&key, &ir) == SGX535_FS_ERR_ARGUMENT &&
          !memcmp(&ir, &sentinel, sizeof(ir)));
    key = (struct sgx535_render_key){.source = SGX535_RENDER_YUV_NV12 + 1u};
    CHECK(sgx535_render_ir(&key, &ir) == SGX535_FS_ERR_ARGUMENT &&
          !memcmp(&ir, &sentinel, sizeof(ir)));
    key = (struct sgx535_render_key){.mask = SGX535_RENDER_MASK_XRGB + 1u};
    CHECK(sgx535_render_ir(&key, &ir) == SGX535_FS_ERR_ARGUMENT &&
          !memcmp(&ir, &sentinel, sizeof(ir)));
    key = (struct sgx535_render_key){.source_repeat = SGX535_RENDER_PAD + 1u};
    CHECK(sgx535_render_ir(&key, &ir) == SGX535_FS_ERR_ARGUMENT &&
          !memcmp(&ir, &sentinel, sizeof(ir)));
    key = (struct sgx535_render_key){.mask_repeat = SGX535_RENDER_PAD + 1u};
    CHECK(sgx535_render_ir(&key, &ir) == SGX535_FS_ERR_ARGUMENT &&
          !memcmp(&ir, &sentinel, sizeof(ir)));
    render_sampling = true;
    for (unsigned source = 0; source <= SGX535_RENDER_XBGR; source++)
        for (unsigned mask = 0; mask <= SGX535_RENDER_MASK_XRGB; mask++)
            for (unsigned repeat = 0; repeat < 3; repeat++)
                for (unsigned mask_repeat = 0; mask_repeat < 3; mask_repeat++)
                    for (unsigned op = 0; op < 2; op++)
                        for (unsigned opaque = 0; opaque < 2; opaque++) {
                            key = (struct sgx535_render_key){(uint8_t)op,
                                                             (uint8_t)source,
                                                             (uint8_t)mask,
                                                             (uint8_t)repeat,
                                                             (uint8_t)mask_repeat,
                                                             (uint8_t)opaque,
                                                             0};
                            CHECK(sgx535_render_ir(&key, &ir) == SGX535_FS_OK);
                            CHECK(ir.count <= SGX535_RENDER_MAX_IR);
                            texture_key = &ir.key;
                            CHECK(sgx535_fs_compile(ir.instruction, ir.count, &ir.key, &body) ==
                                  SGX535_FS_OK);
                            const struct sgx535_fs_epilogue_key epilogue = render_epilogue(&key);
                            CHECK(sgx535_fs_link(&body, &epilogue, &variant) == SGX535_FS_OK);
                            programs++;
                            words_total += variant.instruction_count;
                            for (unsigned r = 0; r < sizeof(coordinate) / sizeof(coordinate[0]);
                                 r++) {
                                struct inputs in = {0};
                                struct sgx535_sim sim;
                                uint32_t target[4];
                                for (unsigned c = 0; c < 4; c++)
                                    in.uniform[c] = sgx535_sim_bits(solid[c]);
                                for (unsigned p = 0; p < 4; p++) {
                                    unsigned char dst[4];
                                    for (unsigned c = 0; c < 4; c++)
                                        dst[c] = (unsigned char)rnd(seed);
                                    target[p] = bgra(dst);
                                    for (unsigned t = 0; t < 2; t++) {
                                        in.varying[p][t][0] = coordinate[(r + p + t) % 7];
                                        in.varying[p][t][1] = coordinate[(r + 2 * p + 3 * t) % 7];
                                    }
                                }
                                load(&sim, &ir.key, &in);
                                for (unsigned p = 0; p < 4; p++)
                                    sim.pixel[p].o[0] = target[p];
                                CHECK(!variant.phase2 && !variant.no_color && !body.per_instance &&
                                      !variant.per_instance);
                                CHECK(
                                    sgx535_sim_run(&sim, variant.words, variant.instruction_count));
                                for (unsigned p = 0; p < 4; p++) {
                                    float src[4], alpha = 1;
                                    bool inside[2] = {true, true};
                                    float at[2][3] = {{0}};
                                    for (unsigned t = 0; t < 2; t++)
                                        for (unsigned axis = 0; axis < 2; axis++) {
                                            float v = in.varying[p][t][axis];
                                            unsigned mode = t ? mask_repeat : repeat;
                                            bool normal = mode == SGX535_RENDER_NORMAL;
                                            inside[t] &=
                                                mode != SGX535_RENDER_NONE || (v >= 0 && v < 1);
                                            at[t][axis] = normal ? v - floorf(v) : v;
                                        }
                                    if (source == SGX535_RENDER_SOLID)
                                        memcpy(src, solid, sizeof(src));
                                    else {
                                        stored(0, at[0], 2, src);
                                        if (source == SGX535_RENDER_XBGR) {
                                            const float red = src[0];
                                            src[0] = src[2];
                                            src[2] = red;
                                        }
                                        if (source == SGX535_RENDER_XRGB ||
                                            source == SGX535_RENDER_XBGR)
                                            src[3] = 1;
                                        else if (source == SGX535_RENDER_A8) {
                                            src[3] = src[0];
                                            src[0] = src[1] = src[2] = 0;
                                        }
                                        if (!inside[0])
                                            memset(src, 0, sizeof(src));
                                    }
                                    if (mask)
                                        alpha = inside[1] ? render_mask_alpha(mask, at[1]) : 0;
                                    for (unsigned c = 0; c < 4; c++)
                                        src[c] *= alpha;
                                    /* xRGB's written high byte is undefined,
                                     * as in the unchanged X quad oracle. */
                                    for (unsigned c = 0; c < (opaque ? 3u : 4u); c++) {
                                        unsigned shift = 8u * (unsigned)"\2\1\0\3"[c];
                                        double dst =
                                            opaque && c == 3
                                                ? 1
                                                : (double)(target[p] >> shift & 0xffu) / 255;
                                        double value = op == SGX535_RENDER_SRC
                                                           ? src[c]
                                                           : src[c] + dst * (1 - src[3]);
                                        int want = (int)lrint(fmin(1, fmax(0, value)) * 255);
                                        int got = (int)(sim.pixel[p].o[0] >> shift & 0xffu);
                                        if (abs(want - got) > 1 && failures < 12)
                                            fprintf(stderr,
                                                    "render s%u m%u r%u/%u op%u x%u "
                                                    "round%u p%u c%u: %d != %d\n",
                                                    source, mask, repeat, mask_repeat, op, opaque,
                                                    r, p, c, got, want);
                                        CHECK(abs(want - got) <= 1);
                                    }
                                }
                            }
                        }
    render_sampling = false;
    texture_key = NULL;
}

/* The DDX's inside twin: for footprints inside their operands, None read as Pad writes the
 * coverage program's exact bytes with fewer instructions; any other footprint keeps the key. */
static uint32_t render_run_ir(const struct sgx535_render_ir *ir,
                              const struct sgx535_render_key *key, const struct inputs *in,
                              const uint32_t target[4], uint32_t out[4])
{
    const struct sgx535_fs_epilogue_key epilogue = render_epilogue(key);
    struct sgx535_sim sim;
    texture_key = &ir->key;
    CHECK(sgx535_fs_compile(ir->instruction, ir->count, &ir->key, &body) == SGX535_FS_OK);
    CHECK(sgx535_fs_link(&body, &epilogue, &variant) == SGX535_FS_OK);
    load(&sim, &ir->key, in);
    for (unsigned p = 0; p < 4; p++)
        sim.pixel[p].o[0] = target[p];
    CHECK(sgx535_sim_run(&sim, variant.words, variant.instruction_count));
    for (unsigned p = 0; p < 4; p++)
        out[p] = sim.pixel[p].o[0];
    texture_key = NULL;
    return variant.instruction_count;
}

static uint32_t render_run(const struct sgx535_render_key *key, const struct inputs *in,
                           const uint32_t target[4], uint32_t out[4])
{
    struct sgx535_render_ir ir;
    CHECK(sgx535_render_ir(key, &ir) == SGX535_FS_OK);
    return render_run_ir(&ir, key, in, target, out);
}

/* The family's F32 channel path with its products by 1 unfolded: each output multiplied
 * by the constant 1.0 (value 1) again, which keeps the texel or uniform in F32 to the pack. */
static void render_f32_outputs(const struct sgx535_render_ir *ir, struct sgx535_render_ir *out)
{
    uint16_t map[SGX535_RENDER_MAX_IR];
    *out = *ir;
    out->count = 0;
    for (uint32_t i = 0; i < ir->count; i++) {
        struct sgx535_fs_instruction in = ir->instruction[i];
        for (unsigned k = 0; k < 4; k++)
            in.src[k] = in.src[k] < i ? map[in.src[k]] : in.src[k];
        CHECK(out->count + 2u <= SGX535_RENDER_MAX_IR);
        if (in.op == SGX535_FS_OUTPUT) {
            out->instruction[out->count] =
                (struct sgx535_fs_instruction){.op = SGX535_FS_MUL, .src = {in.src[0], 1}};
            in.src[0] = (uint16_t)out->count++;
        }
        map[i] = (uint16_t)out->count;
        out->instruction[out->count++] = in;
    }
}

/* Every key's program writes the bytes of its F32 channel path, in and out of bounds, with no
 * more instructions; the Over ARGB twin is the epilogue's blend alone. */
static void render_bytes(unsigned *seed)
{
    static const float coordinate[] = {-1.25f, -0.001f, 0, .5f / 1024, .375f, .999f, 1, 2.25f};
    static const float solid[4][4] = {
        {.125f, .25f, .375f, .5f}, {0, 0, 0, 0}, {1, 1, 1, 1}, {.2f, .4f, .6f, .8f}};
    static struct sgx535_render_ir ir, f32;
    render_sampling = true;
    for (unsigned source = 0; source <= SGX535_RENDER_YUV_UYVY; source++)
        for (unsigned mask = 0; mask <= SGX535_RENDER_MASK_XRGB; mask++)
            for (unsigned repeat = 0; repeat < 3; repeat++)
                for (unsigned mask_repeat = 0; mask_repeat < 3; mask_repeat++)
                    for (unsigned op = 0; op < 2; op++)
                        for (unsigned opaque = 0; opaque < 2; opaque++) {
                            const struct sgx535_render_key key = {(uint8_t)op,
                                                                  (uint8_t)source,
                                                                  (uint8_t)mask,
                                                                  (uint8_t)repeat,
                                                                  (uint8_t)mask_repeat,
                                                                  (uint8_t)opaque,
                                                                  0};
                            if (sgx535_render_ir(&key, &ir) != SGX535_FS_OK ||
                                source >= SGX535_RENDER_YUV_PLANAR)
                                continue; /* video outputs were never multiplied */
                            render_f32_outputs(&ir, &f32);
                            for (unsigned r = 0; r < 2 * sizeof(coordinate) / sizeof(coordinate[0]);
                                 r++) {
                                struct inputs in = {0};
                                uint32_t target[4], want[4], got[4];
                                for (unsigned c = 0; c < 4; c++)
                                    in.uniform[c] = sgx535_sim_bits(solid[r % 4][c]);
                                for (unsigned p = 0; p < 4; p++) {
                                    unsigned char dst[4];
                                    for (unsigned c = 0; c < 4; c++)
                                        dst[c] = (unsigned char)rnd(seed);
                                    target[p] = bgra(dst);
                                    for (unsigned t = 0; t < 2; t++) {
                                        in.varying[p][t][0] = coordinate[(r + p + t) % 8];
                                        in.varying[p][t][1] = coordinate[(r + 2 * p + 3 * t) % 8];
                                    }
                                }
                                const uint32_t long_count =
                                    render_run_ir(&f32, &key, &in, target, want);
                                const uint32_t short_count =
                                    render_run_ir(&ir, &key, &in, target, got);
                                CHECK(short_count <= long_count);
                                if (op == SGX535_RENDER_OVER && source == SGX535_RENDER_ARGB &&
                                    !mask && repeat == SGX535_RENDER_PAD)
                                    CHECK(short_count == 1 && long_count > 1);
                                for (unsigned p = 0; p < 4; p++) {
                                    if (got[p] != want[p] && failures < 12)
                                        fprintf(stderr,
                                                "render bytes s%u m%u r%u/%u op%u x%u round%u "
                                                "p%u: %08x != %08x\n",
                                                source, mask, repeat, mask_repeat, op, opaque, r, p,
                                                got[p], want[p]);
                                    CHECK(got[p] == want[p]);
                                }
                            }
                        }
    render_sampling = false;
}

static void render_inside(unsigned *seed)
{
    /* Pixel centres of footprints inside a 1024-texel operand: (x + 0.5) / 1024 for x in 0..1023. */
    static const float coordinate[] = {.5f / 1024, 3.5f / 1024, .375f, .5f, 1023.5f / 1024};
    static const float solid[4] = {.125f, .25f, .375f, .5f};
    const bool both[2] = {true, true}, none[2] = {false, false};
    /* The footprint rule: inside on both axes, edges included; empty or outside is not. */
    CHECK(sgx535_render_footprint_inside(0, 0, 1024, 768, 1024, 768));
    CHECK(sgx535_render_footprint_inside(1000, 700, 24, 68, 1024, 768));
    CHECK(!sgx535_render_footprint_inside(-1, 0, 10, 10, 1024, 768));
    CHECK(!sgx535_render_footprint_inside(0, -1, 10, 10, 1024, 768));
    CHECK(!sgx535_render_footprint_inside(1, 0, 1024, 768, 1024, 768));
    CHECK(!sgx535_render_footprint_inside(0, 1, 1024, 768, 1024, 768));
    CHECK(!sgx535_render_footprint_inside(0, 0, 0, 10, 1024, 768));
    CHECK(!sgx535_render_footprint_inside(0, 0, 10, 0, 1024, 768));
    CHECK(!sgx535_render_footprint_inside(INT32_MAX, 0, INT32_MAX, 1, INT32_MAX,
                                          1)); /* no int wrap */
    render_sampling = true;
    for (unsigned source = 0; source <= SGX535_RENDER_YUV_UYVY; source++)
        for (unsigned mask = 0; mask <= SGX535_RENDER_MASK_XRGB; mask++)
            for (unsigned repeat = 0; repeat < 3; repeat++)
                for (unsigned mask_repeat = 0; mask_repeat < 3; mask_repeat++)
                    for (unsigned op = 0; op < 2; op++)
                        for (unsigned opaque = 0; opaque < 2; opaque++) {
                            const struct sgx535_render_key key = {(uint8_t)op,
                                                                  (uint8_t)source,
                                                                  (uint8_t)mask,
                                                                  (uint8_t)repeat,
                                                                  (uint8_t)mask_repeat,
                                                                  (uint8_t)opaque,
                                                                  0};
                            struct sgx535_render_ir ir;
                            if (sgx535_render_ir(&key, &ir) != SGX535_FS_OK)
                                continue; /* a video key outside Xv's Src/no-mask/Pad */
                            /* Out of bounds: the key and so its coverage program stay. */
                            const struct sgx535_render_key kept =
                                sgx535_render_key_inside(&key, none);
                            CHECK(!memcmp(&kept, &key, sizeof(key)));
                            const struct sgx535_render_key twin =
                                sgx535_render_key_inside(&key, both);
                            const bool sampled =
                                source != SGX535_RENDER_SOLID && source < SGX535_RENDER_YUV_PLANAR;
                            CHECK(twin.op == key.op && twin.source == key.source &&
                                  twin.mask == key.mask && twin.target_opaque == key.target_opaque);
                            CHECK(twin.source_repeat == (sampled && repeat == SGX535_RENDER_NONE
                                                             ? SGX535_RENDER_PAD
                                                             : repeat));
                            CHECK(twin.mask_repeat == (mask && mask_repeat == SGX535_RENDER_NONE
                                                           ? SGX535_RENDER_PAD
                                                           : mask_repeat));
                            if (!memcmp(&twin, &key, sizeof(key)))
                                continue;
                            for (unsigned r = 0; r < sizeof(coordinate) / sizeof(coordinate[0]);
                                 r++) {
                                struct inputs in = {0};
                                uint32_t target[4], want[4], got[4];
                                for (unsigned c = 0; c < 4; c++)
                                    in.uniform[c] = sgx535_sim_bits(solid[c]);
                                for (unsigned p = 0; p < 4; p++) {
                                    unsigned char dst[4];
                                    for (unsigned c = 0; c < 4; c++)
                                        dst[c] = (unsigned char)rnd(seed);
                                    target[p] = bgra(dst);
                                    for (unsigned t = 0; t < 2; t++) {
                                        in.varying[p][t][0] = coordinate[(r + p + t) % 5];
                                        in.varying[p][t][1] = coordinate[(r + 2 * p + 3 * t) % 5];
                                    }
                                }
                                const uint32_t long_count = render_run(&key, &in, target, want);
                                const uint32_t short_count = render_run(&twin, &in, target, got);
                                CHECK(short_count < long_count);
                                for (unsigned p = 0; p < 4; p++) {
                                    if (got[p] != want[p] && failures < 12)
                                        fprintf(stderr,
                                                "render inside s%u m%u r%u/%u op%u x%u round%u "
                                                "p%u: %08x != %08x\n",
                                                source, mask, repeat, mask_repeat, op, opaque, r, p,
                                                got[p], want[p]);
                                    CHECK(got[p] == want[p]);
                                }
                            }
                        }
    render_sampling = false;
}

/* ---- Video keys (Xv, VA NV12): BT.601 and BT.709, limited range ---------------------- */
/* The matrix the keys under test name (0 BT.601, 1 BT.709). */
static unsigned video_bt709;
/* The textbook matrix in double (BT.601 Kr 0.299, Kb 0.114; BT.709 Kr 0.2126, Kb 0.0722; luma
 * 16-235, chroma 16-240) for the codes Y, CB, CR: the decoder's R and B from the
 * colour-difference signals, G from Y = Kr R + Kg G + Kb B. */
static void bt601(double y, double cb, double cr, double rgb[3])
{
    const double kr = video_bt709 ? 0.2126 : 0.299, kb = video_bt709 ? 0.0722 : 0.114,
                 kg = 1.0 - kr - kb, luma = (y - 16.0) / 219.0;
    rgb[0] = luma + 2.0 * (1.0 - kr) * (cr - 128.0) / 224.0;
    rgb[2] = luma + 2.0 * (1.0 - kb) * (cb - 128.0) / 224.0;
    rgb[1] = (luma - kr * rgb[0] - kb * rgb[2]) / kg;
}

/* The byte the saturating pack gives a colour value. */
static unsigned video_byte(double value)
{
    return (unsigned)lrint(255.0 * fmin(1.0, fmax(0.0, value)));
}

/* The decoder as the program's constants, for the bytes' normalized values: the code offsets
 * folded in. out = offset + y Y + u U + v V, each constant per output channel. */
struct video_matrix {
    double offset[3], y[3], u[3], v[3];
};
static struct video_matrix video_matrix(void)
{
    struct video_matrix m;
    double zero[3], one[3];
    bt601(0, 0, 0, zero);
    for (unsigned c = 0; c < 3; c++)
        m.offset[c] = zero[c];
    for (unsigned input = 0; input < 3; input++) {
        double *column = input == 0 ? m.y : input == 1 ? m.u : m.v;
        bt601(input == 0 ? 255 : 0, input == 1 ? 255 : 0, input == 2 ? 255 : 0, one);
        for (unsigned c = 0; c < 3; c++)
            column[c] = one[c] - zero[c];
    }
    return m;
}

static bool has_constant(const struct sgx535_render_ir *ir, float value)
{
    for (uint32_t i = 0; i < ir->count; i++)
        if (ir->instruction[i].op == SGX535_FS_CONST &&
            ir->instruction[i].imm == sgx535_sim_bits(value))
            return true;
    return false;
}

static void video_fill(struct video_image *image, unsigned set, unsigned *seed)
{
    for (unsigned row = 0; row < VIDEO_H; row++)
        for (unsigned x = 0; x < VIDEO_W; x++) {
            const unsigned i = row * VIDEO_W + x;
            image->y[row][x] = (uint8_t)(set == 0 ? i * 5u : set == 1 ? (unsigned)rnd(seed) : i);
            if (x < VIDEO_W / 2) {
                const unsigned k = row * (VIDEO_W / 2) + x;
                image->cb[row][x] = (uint8_t)(set == 0   ? k * 11u + row * 37u
                                              : set == 1 ? (unsigned)rnd(seed)
                                                         : 128u);
                image->cr[row][x] = (uint8_t)(set == 0   ? 255u - k * 5u - row * 71u
                                              : set == 1 ? (unsigned)rnd(seed)
                                                         : 128u);
            }
        }
}

/* VA bob's two passes (src/va/va_bob.c): two NEAREST reads at TC0 and TC1, each channel
 * (a + b + 1) >> 1 of the two bytes exactly, for every byte pair: luma to R, chroma U to B and V
 * to G, the other channels 0 and alpha 255 (RGB8). The planar frame serves sampler 0 from its Y
 * plane and sampler 1 from its chroma (one byte, U8; the NV12 frame's U88 pair for chroma). */
static void bob_mean_words(void)
{
    static struct sgx535_render_ir ir;
    static struct video_image image;
    struct sgx535_sim sim;
    unsigned pixels = 0, instructions[2] = {0};
    for (unsigned chroma = 0; chroma < 2; chroma++) {
        unsigned fs_ops = 0;
        CHECK(pb_va_bob_ir(chroma != 0, &ir) == SGX535_FS_OK);
        for (uint32_t i = 0; i < ir.count; i++)
            fs_ops += ir.instruction[i].op == SGX535_FS_TEX;
        CHECK(fs_ops == 2u);
        CHECK(sgx535_fs_compile(ir.instruction, ir.count, &ir.key, &body) == SGX535_FS_OK);
        CHECK(sgx535_fs_link(&body, &pb_va_epilogue, &variant) == SGX535_FS_OK);
        CHECK(!variant.phase2 && !variant.no_color);
        instructions[chroma] = variant.instruction_count;
        image = (struct video_image){.planar = true, .nv12 = chroma != 0};
        video_sampling = &image;
        texture_key = &ir.key;
        /* Pairs (a, b) four at a time: sampler 0 reads Y row 0, sampler 1 chroma row 0. */
        for (unsigned pair = 0; pair < 65536u; pair += 4) {
            struct inputs in = {0};
            float c0[4][3] = {{0}}, c1[4][3] = {{0}};
            for (unsigned p = 0; p < 4; p++) {
                const unsigned a = (pair + p) >> 8, b = (pair + p) & 255u;
                image.y[0][p] = (uint8_t)a;
                image.cb[0][p] = (uint8_t)b;
                image.cr[0][p] = (uint8_t)(255u - b);
                c0[p][0] = ((float)p + 0.5f) / (float)VIDEO_W;
                c1[p][0] = ((float)p + 0.5f) / (float)(VIDEO_W / 2u);
                c0[p][1] = c1[p][1] = 0.25f / (float)VIDEO_H;
                for (unsigned k = 0; k < 2; k++) {
                    in.varying[p][0][k] = c0[p][k];
                    in.varying[p][1][k] = c1[p][k];
                }
            }
            load(&sim, &ir.key, &in);
            CHECK(sgx535_sim_run(&sim, variant.words, variant.instruction_count));
            for (unsigned p = 0; p < 4; p++, pixels++) {
                const unsigned a = (pair + p) >> 8, b = (pair + p) & 255u;
                const uint32_t mean_ab = (a + b + 1u) >> 1, mean_av = (a + 255u - b + 1u) >> 1;
                /* B8G8R8A8: B in bits 7:0, G 15:8, R 23:16, A 31:24 */
                const uint32_t want = chroma ? mean_ab | mean_av << 8 | UINT32_C(0xff) << 24
                                             : mean_ab << 16 | UINT32_C(0xff) << 24;
                CHECK(sim.pixel[p].o[0] == want);
            }
        }
    }
    video_sampling = NULL;
    texture_key = NULL;
    printf("bob: luma %u, chroma %u instructions; %u pixels (a + b + 1) >> 1 exact\n",
           instructions[0], instructions[1], pixels);
}

/* The reference bob of one plane: output row Y of field P from field
 * rows k = floor((Y - P) / 2) (true floor) and k + 1, clamped to [0, ROWS - 1]; the row itself on
 * its own parity. Returns the two field rows the row averages. */
static void bob_reference_rows(int y, int p, int rows, int out[2])
{
    const int d = y - p, k = d >= 0 ? d / 2 : -((1 - d) / 2);
    const int lo = k < 0 ? 0 : k > rows - 1 ? rows - 1 : k;
    const int hi = d % 2 == 0 ? lo : k + 1 < 0 ? 0 : k + 1 > rows - 1 ? rows - 1 : k + 1;
    out[0] = lo, out[1] = hi;
}

/* Every band of every pass for heights 3 to 1088, both fields, both planes and crop rows 0 and 4:
 * each output row's pixel-centre t, interpolated along its quad as the rasterizer does, is
 * fetched NEAREST with a coordinate error of up to 1/16 texel either way; both taps must read
 * the reference's field rows, inside the view, and the quads must tile the plane's rows. */
static void bob_band_taps(void)
{
    unsigned rows_checked = 0;
    for (uint32_t height = 3; height <= 1088u; height++)
        for (uint32_t field = 0; field < 2; field++)
            for (uint32_t y0 = 0; y0 <= 4; y0 += 4)
                for (unsigned chroma = 0; chroma < 2; chroma++) {
                    const struct pb_va_bob_job job = {.src = {2048, 2048u * 1120u, 1920, 1100},
                                                      .out = {2048, 2048u * 1120u, 1920, 1100},
                                                      .y = y0,
                                                      .width = 64,
                                                      .height = height,
                                                      .field = (uint8_t)field};
                    struct pb_va_bob_plane pl;
                    CHECK(pb_va_bob_plane(&job, chroma != 0, &pl));
                    const int rows = (int)pl.view_height;
                    CHECK(pl.view_pitch == 4096u &&
                          pl.view_offset == (chroma ? job.src.chroma_offset : 0u) +
                                                ((chroma ? y0 / 2u : y0) + field) * 2048u);
                    CHECK(pl.target_height == (chroma ? (height + 1u) / 2u : height));
                    CHECK(rows == (int)((pl.target_height - field + 1u) / 2u) && rows >= 1);
                    float next = 0;
                    for (uint32_t q = 0; q < pl.quad_count; q++) {
                        const struct pb_va_bob_quad *b = &pl.quad[q];
                        CHECK(b->y0 == next && b->y1 > b->y0);
                        next = b->y1;
                        float v[6][8];
                        pb_va_bob_vertices(&pl, q, v);
                        CHECK(fabs(v[0][1] - (1.0 - 2.0 * b->y0 / pl.target_height)) < 1e-6);
                        for (int y = (int)b->y0; y < (int)b->y1; y++, rows_checked++) {
                            const float f = ((float)y + 0.5f - b->y0) / (b->y1 - b->y0);
                            int want[2];
                            bob_reference_rows(y, (int)field, rows, want);
                            for (unsigned tap = 0; tap < 2; tap++) {
                                const float *t = tap ? b->t1 : b->t0;
                                const float s = (t[0] + (t[1] - t[0]) * f) * (float)rows;
                                for (int e = -1; e <= 1; e += 2) {
                                    const int row = (int)floorf(s + (float)e / 16.0f);
                                    CHECK(row == want[tap] && row >= 0 && row < rows);
                                }
                            }
                        }
                    }
                    CHECK(next == (float)pl.target_height);
                }
    /* The copy reads every row of the region once. */
    const struct pb_va_bob_job copy = {.src = {1024, 1024u * 576u, 720, 576},
                                       .out = {1024, 1024u * 576u, 720, 576},
                                       .width = 720,
                                       .height = 576,
                                       .copy = true};
    struct pb_va_bob_plane pl;
    CHECK(pb_va_bob_plane(&copy, true, &pl) && pl.quad_count == 1u && pl.view_height == 288u &&
          pl.view_pitch == 1024u && pl.view_offset == 1024u * 576u && pl.view_width == 360u);
    printf("bob: %u rows, every tap on its reference field row\n", rows_checked);
}

/* Jobs the draw refuses: an odd or unaligned origin, too small, outside, too wide a stride. */
static void bob_refusals(void)
{
    const struct pb_va_bob_job good = {.src = {1024, 1024u * 576u, 720, 576},
                                       .out = {1024, 1024u * 576u, 720, 576},
                                       .width = 720,
                                       .height = 576};
    struct pb_va_bob_job j = good;
    CHECK(pb_va_bob_job_valid(&good));
    j.x = 2, j.width = 700;
    CHECK(!pb_va_bob_job_valid(&j));
    j = good, j.y = 2, j.height = 500;
    CHECK(!pb_va_bob_job_valid(&j));
    j = good, j.height = 2;
    CHECK(!pb_va_bob_job_valid(&j));
    j = good, j.width = 1;
    CHECK(!pb_va_bob_job_valid(&j));
    j = good, j.x = 4;
    CHECK(!pb_va_bob_job_valid(&j));
    j = good, j.field = 2;
    CHECK(!pb_va_bob_job_valid(&j));
    j = good, j.out.width = 704;
    CHECK(!pb_va_bob_job_valid(&j));
    j = good, j.src.stride = 4096, j.src.chroma_offset = 4096u * 576u;
    CHECK(!pb_va_bob_job_valid(&j));
    j = good, j.x = 4, j.width = 716;
    CHECK(pb_va_bob_job_valid(&j));
    /* Pixel pairs: a width of 4n + 2 only as the output's whole width. */
    j = good, j.width = 718;
    CHECK(!pb_va_bob_job_valid(&j));
    j.out.width = 718;
    CHECK(pb_va_bob_job_valid(&j));
}

/* Every (Y, U, V) byte triple through the F32 chain the program runs (the unpack's b / 255,
 * then the multiply-adds in the IR's nesting, then the saturating pack) against the double
 * matrix. The step count is the pack's, so only a near-tie can differ, by one. */
static void video_exhaustive(const struct video_matrix *m)
{
    const float ky = (float)m->y[0], kru = (float)m->v[0], ko_r = (float)m->offset[0],
                kgu = (float)m->u[1], kgv = (float)m->v[1], ko_g = (float)m->offset[1],
                kbu = (float)m->u[2], ko_b = (float)m->offset[2];
    unsigned long one_step = 0, worse = 0;
    for (unsigned y = 0; y < 256; y++) {
        const float fy = (float)y / 255.0f;
        for (unsigned u = 0; u < 256; u++) {
            const float fu = (float)u / 255.0f;
            for (unsigned v = 0; v < 256; v++) {
                const float fv = (float)v / 255.0f;
                const float got[3] = {fy * ky + (fv * kru + ko_r),
                                      fy * ky + (fu * kgu + (fv * kgv + ko_g)),
                                      fy * ky + (fu * kbu + ko_b)};
                double want[3];
                bt601(y, u, v, want);
                for (unsigned c = 0; c < 3; c++) {
                    const float clamped =
                        got[c] != got[c] ? 0.0f : fminf(1.0f, fmaxf(0.0f, got[c]));
                    const int step = (int)lrint((double)clamped * 255.0) - (int)video_byte(want[c]);
                    one_step += abs(step) == 1;
                    worse += abs(step) > 1;
                }
            }
        }
    }
    CHECK(worse == 0);
    printf("video: all 2^24 triples in F32: %lu of %lu bytes one step from double, %lu further\n",
           one_step, 3ul << 24, worse);
}

struct video_run {
    const struct video_image *image;
    const struct sgx535_fs_key *key;
    const char *name;
    unsigned set, up;
    bool opaque;
    unsigned worst;
    unsigned long one_step, bytes;
};

/* One quad of output pixels at (X0, Y0) of the image enlarged `up` times, on the compiled
 * variant, against the double reference. */
static void video_quad(struct video_run *run, unsigned x0, unsigned y0)
{
    const struct video_image *image = run->image;
    struct inputs in = {0};
    struct sgx535_sim sim;
    unsigned luma[4][2];
    for (unsigned p = 0; p < 4; p++) {
        /* The output pixel's centre in source pixels. */
        const double sx = ((double)(x0 + (p & 1u)) + 0.5) / (double)run->up,
                     sy = ((double)(y0 + (p >> 1)) + 0.5) / (double)run->up;
        luma[p][0] = (unsigned)sx, luma[p][1] = (unsigned)sy;
        in.varying[p][0][0] = (float)(sx / (double)VIDEO_W);
        in.varying[p][0][1] = (float)(sy / (double)VIDEO_H);
    }
    load(&sim, run->key, &in);
    for (unsigned p = 0; p < 4; p++)
        sim.pixel[p].o[0] = 0x5a5a5a5au; /* the target's old bytes */
    CHECK(sgx535_sim_run(&sim, variant.words, variant.instruction_count));
    for (unsigned p = 0; p < 4; p++) {
        const unsigned lx = luma[p][0], ly = luma[p][1],
                       crow = image->planar ? ly & ~1u : ly; /* the planar chroma plane row */
        unsigned got[3];
        double want[3];
        bt601(image->y[ly][lx], image->cb[crow][lx / 2], image->cr[crow][lx / 2], want);
        for (unsigned c = 0; c < 3; c++) {
            const unsigned exact = video_byte(want[c]);
            got[c] = sim.pixel[p].o[0] >> (8u * (unsigned)"\2\1\0"[c]) & 0xffu;
            const unsigned off = got[c] > exact ? got[c] - exact : exact - got[c];
            run->worst = off > run->worst ? off : run->worst;
            run->one_step += off == 1;
            run->bytes++;
            if (off > 1 && failures < 12)
                fprintf(stderr, "video %s set %u up %u (%u,%u) c%u: %u != %u\n", run->name,
                        run->set, run->up, x0 + (p & 1u), y0 + (p >> 1), c, got[c], exact);
            CHECK(off <= 1);
        }
        /* U = V = 128: one byte for R, G and B, and the reference's own; no (Y - 16) 255 / 219
         * is within 1/438 of a rounding tie. */
        if (run->set == 2)
            CHECK(got[0] == got[1] && got[1] == got[2] && got[0] == video_byte(want[0]));
        if (!run->opaque) /* alpha one on an ARGB target */
            CHECK(sim.pixel[p].o[0] >> 24 == 255u);
    }
}

static void video_family(unsigned *seed)
{
    static const char *const name[] = {"planar", "YUY2", "UYVY", "NV12"};
    static struct video_image image;
    struct video_matrix m;
    struct sgx535_render_ir ir, sentinel;
    struct sgx535_render_key key;
    struct video_run total = {0};
    /* Only opaque Src, no mask, Pad: every other key is refused with the output unchanged. */
    memset(&sentinel, 0xa5, sizeof(sentinel));
    for (unsigned kind = 0; kind < 4; kind++)
        for (unsigned refusal = 0; refusal < 6; refusal++) {
            key = (struct sgx535_render_key){.op = SGX535_RENDER_SRC,
                                             .source = (uint8_t)(SGX535_RENDER_YUV_PLANAR + kind),
                                             .source_repeat = SGX535_RENDER_PAD,
                                             .target_opaque = 1};
            if (refusal == 0)
                key.op = SGX535_RENDER_OVER;
            else if (refusal == 1)
                key.mask = SGX535_RENDER_MASK_A8;
            else if (refusal == 2)
                key.source_repeat = SGX535_RENDER_NONE;
            else if (refusal == 3)
                key.source_repeat = SGX535_RENDER_NORMAL;
            else if (refusal == 4)
                key.target_opaque = 2;
            else
                key.matrix = SGX535_RENDER_BT709 + 1u;
            ir = sentinel;
            CHECK(sgx535_render_ir(&key, &ir) == SGX535_FS_ERR_ARGUMENT &&
                  !memcmp(&ir, &sentinel, sizeof(ir)));
        }
    /* A matrix on a non-video source is refused. */
    key = (struct sgx535_render_key){.source = SGX535_RENDER_ARGB, .matrix = SGX535_RENDER_BT709};
    ir = sentinel;
    CHECK(sgx535_render_ir(&key, &ir) == SGX535_FS_ERR_ARGUMENT &&
          !memcmp(&ir, &sentinel, sizeof(ir)));
    for (unsigned matrix = 0; matrix < 2; matrix++) {
        video_bt709 = matrix;
        m = video_matrix();
        CHECK((float)m.y[0] == (float)m.y[1] && (float)m.y[0] == (float)m.y[2]);
        CHECK(m.u[0] == 0.0 && m.v[2] == 0.0);
        for (unsigned kind = 0; kind < 4; kind++)
            for (unsigned opaque = 0; opaque < 2; opaque++) {
                key =
                    (struct sgx535_render_key){.op = SGX535_RENDER_SRC,
                                               .source = (uint8_t)(SGX535_RENDER_YUV_PLANAR + kind),
                                               .source_repeat = SGX535_RENDER_PAD,
                                               .target_opaque = (uint8_t)opaque,
                                               .matrix = (uint8_t)matrix};
                CHECK(sgx535_render_ir(&key, &ir) == SGX535_FS_OK);
                CHECK(ir.count <= SGX535_RENDER_MAX_IR);
                /* Every constant of the matrix is in the IR as the float nearest the double: a
             * mistyped digit shows here. */
                CHECK(has_constant(&ir, (float)m.y[0]) && has_constant(&ir, (float)m.v[0]) &&
                      has_constant(&ir, (float)m.offset[0]) && has_constant(&ir, (float)m.u[1]) &&
                      has_constant(&ir, (float)m.v[1]) && has_constant(&ir, (float)m.offset[1]) &&
                      has_constant(&ir, (float)m.u[2]) && has_constant(&ir, (float)m.offset[2]));
                /* NV12 reads exactly samplers 0 (U8) and 1 (U88) */
                if (kind == 3) {
                    unsigned reads = 0;
                    for (uint32_t i = 0; i < ir.count; i++)
                        if (ir.instruction[i].op == SGX535_FS_TEX) {
                            CHECK(ir.instruction[i].index < 2u);
                            reads |= 1u << ir.instruction[i].index;
                        }
                    CHECK(reads == 3u && ir.key.sampler[0].result == SGX535_FS_RESULT_U8 &&
                          ir.key.sampler[1].result == SGX535_FS_RESULT_U88);
                }
                CHECK(sgx535_fs_compile(ir.instruction, ir.count, &ir.key, &body) == SGX535_FS_OK);
                const struct sgx535_fs_epilogue_key epilogue = render_epilogue(&key);
                CHECK(sgx535_fs_link(&body, &epilogue, &variant) == SGX535_FS_OK);
                programs++;
                words_total += variant.instruction_count;
                /* The Render program's limits: one phase, a colour write, the frame's 12 pixel
             * issues. */
                CHECK(!variant.phase2 && !variant.no_color && !body.per_instance &&
                      !variant.per_instance && variant.iteration_count <= 12u);
                printf("video %s %s, %s target: %u instructions, %u temps, %u iterations, %u SA\n",
                       name[kind], matrix ? "BT.709" : "BT.601", opaque ? "RGB8" : "ARGB",
                       variant.instruction_count, variant.temps, variant.iteration_count,
                       variant.constant_count);
                /* Ramps, random bytes, then grey; at the source's size and enlarged twice. */
                for (unsigned set = 0; set < 3; set++) {
                    video_fill(&image, set, seed);
                    image.planar = kind == 0 || kind == 3, image.uyvy = kind == 2,
                    image.nv12 = kind == 3;
                    video_sampling = &image;
                    for (unsigned up = 1; up <= 2; up++) {
                        struct video_run run = {.image = &image,
                                                .key = &ir.key,
                                                .name = name[kind],
                                                .set = set,
                                                .up = up,
                                                .opaque = opaque};
                        for (unsigned y0 = 0; y0 < VIDEO_H * up; y0 += 2)
                            for (unsigned x0 = 0; x0 < VIDEO_W * up; x0 += 2)
                                video_quad(&run, x0, y0);
                        total.worst = run.worst > total.worst ? run.worst : total.worst;
                        total.one_step += run.one_step, total.bytes += run.bytes;
                    }
                }
            }
        video_exhaustive(&m);
    }
    video_sampling = NULL;
    video_bt709 = 0;
    CHECK(total.worst <= 1);
    printf("video: %lu of %lu sampled bytes one step from double, largest error %u\n",
           total.one_step, total.bytes, total.worst);
}

static bool no_skipinv(const struct sgx535_fs_program *p)
{
    for (uint32_t k = 0; k < p->instruction_count; k++)
        if (p->words[2u * k + 1u] >> 27 != 31u && (p->words[2u * k + 1u] >> 23 & 1u))
            return false;
    return true;
}

/* FETCH: a per-pixel F32 index, saturated and masked inside the padded extent,
 * through the words' independent model; the lanes outlive the fetch. */
static void constant_memory(void)
{
    static struct sgx535_sim sim;
    static uint32_t memory[1u + 16u + 3u];
    static const float index[4] = {0.0f, 5.0f, 100.0f, -3.0f};
    static const unsigned expect[4] = {0, 5, 4, 0};
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {0};
    uint32_t code[2u * (SGX535_FS_MAX_WORDS / 2u + 1u)], pa;
    uint16_t in, fetch, lane[4];
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned k = 0; k < 16; k++)
        memory[1u + k] = sgx535_sim_bits((float)k + 0.5f);
    key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 1, 0};
    in = add(b, I(.op = SGX535_FS_INPUT));
    fetch = add(b, I(.op = SGX535_FS_FETCH, .src = {in}));
    for (unsigned c = 0; c < 4; c++)
        lane[c] = add(b, I(.op = SGX535_FS_FETCHC, .comp = (uint8_t)c, .src = {fetch}));
    outputs(b, lane[3], lane[2], lane[1], lane[0]);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    CHECK(body.constant_count == 2 && body.constant[1].kind == SGX535_FS_CONSTANT_MEMORY_MASK);
    memcpy(code, body.words, 8u * body.instruction_count);
    code[2u * body.instruction_count] = 0;
    code[2u * body.instruction_count + 1u] = 0xf8040140u;
    memset(&sim, 0, sizeof(sim));
    sim.memory = memory, sim.memory_base = 0x1000u, sim.memory_words = 20;
    sim.sa[0] = 0x1000u, sim.sa[1] = 15;
    pa = body.iteration[0].pa;
    for (unsigned p = 0; p < 4; p++)
        sim.pixel[p].pa[pa] = sgx535_sim_bits(index[p]);
    CHECK(sgx535_sim_run(&sim, code, body.instruction_count + 1u));
    for (unsigned p = 0; p < 4; p++)
        for (unsigned c = 0; c < 4; c++)
            CHECK(sim.pixel[p].r[body.color[c].number] ==
                  sgx535_sim_bits((float)(expect[p] + 3u - c) + 0.5f));

    /* an isolated varying loop keeps arrays as selects (the adapter's choice); a fetch in a quad
     * program runs in its invalid pixels too */
    b->n = 0;
    in = add(b, I(.op = SGX535_FS_INPUT));
    fetch = add(b, I(.op = SGX535_FS_FETCH, .src = {in}));
    lane[0] = add(b, I(.op = SGX535_FS_FETCHC, .src = {fetch}));
    lane[1] = op1(b, SGX535_FS_DDX, in);
    outputs(b, lane[0], lane[1], lane[0], lane[0]);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK && no_skipinv(&body));
    free(b);
}

/* FETCH with a constant index (a uniform vec4 past SA): a limm into the first temporary,
 * the lanes of the copy's words at that index, and no SA word beyond the memory mask; the
 * lanes outlive the fetch and a second fetch is another limm. */
static void constant_memory_index(void)
{
    static struct sgx535_sim sim;
    static uint32_t memory[1u + 16u + 3u];
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {0};
    uint32_t code[2u * (SGX535_FS_MAX_WORDS / 2u + 1u)], limms = 0;
    uint16_t first, second, lane[4], other;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned k = 0; k < 16; k++)
        memory[1u + k] = sgx535_sim_bits((float)k + 0.5f);
    /* the vec4 at index 8, lanes 3 to 0 as the colour, then the vec4 at 4 beside the lane 1 of
     * the first (fetched again for lane 2: the adapter's one per block is its own business) */
    first = add(b, I(.op = SGX535_FS_FETCH, .comp = 1, .index = 8));
    for (unsigned c = 0; c < 4; c++)
        lane[c] = add(b, I(.op = SGX535_FS_FETCHC, .comp = (uint8_t)c, .src = {first}));
    second = add(b, I(.op = SGX535_FS_FETCH, .comp = 1, .index = 4));
    other = add(b, I(.op = SGX535_FS_FETCHC, .comp = 2, .src = {second}));
    outputs(b, lane[3], lane[2], other, lane[0]);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    /* sa0 and the mask: the index takes no register */
    CHECK(body.constant_count == 2 && body.constant[1].kind == SGX535_FS_CONSTANT_MEMORY_MASK);
    /* a limm is the decoder's mov of an immediate: the indices 8.0 and 4.0 */
    for (uint32_t k = 0; k < body.instruction_count; k++) {
        char text[160];
        limms += sgx535_sim_text(body.words[2u * k], body.words[2u * k + 1u], text, sizeof(text)) &&
                 (strstr(text, "mov.skipinv r0, #0x41000000") ||
                  strstr(text, "mov.skipinv r0, #0x40800000"));
    }
    CHECK(limms == 2);
    memcpy(code, body.words, 8u * body.instruction_count);
    code[2u * body.instruction_count] = 0;
    code[2u * body.instruction_count + 1u] = 0xf8040140u;
    memset(&sim, 0, sizeof(sim));
    sim.memory = memory, sim.memory_base = 0x1000u, sim.memory_words = 20;
    sim.sa[0] = 0x1000u, sim.sa[1] = 15;
    CHECK(sgx535_sim_run(&sim, code, body.instruction_count + 1u));
    for (unsigned p = 0; p < 4; p++) {
        CHECK(sim.pixel[p].r[body.color[0].number] == sgx535_sim_bits(11.5f));
        CHECK(sim.pixel[p].r[body.color[1].number] == sgx535_sim_bits(10.5f));
        CHECK(sim.pixel[p].r[body.color[2].number] == sgx535_sim_bits(6.5f));
        CHECK(sim.pixel[p].r[body.color[3].number] == sgx535_sim_bits(8.5f));
    }

    /* A quad program fetches in its invalid pixels too: with three of the quad's pixels invalid
     * and their registers stale, the valid pixel's derivative of a fetched constant is exactly 0
     * and its value the dword's. */
    b->n = 0;
    first = add(b, I(.op = SGX535_FS_FETCH, .comp = 1, .index = 8));
    lane[0] = add(b, I(.op = SGX535_FS_FETCHC, .src = {first}));
    lane[1] = op1(b, SGX535_FS_DDX, lane[0]);
    lane[2] = op1(b, SGX535_FS_DDY, lane[0]);
    outputs(b, lane[0], lane[1], lane[2], lane[0]);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    memcpy(code, body.words, 8u * body.instruction_count);
    code[2u * body.instruction_count] = 0;
    code[2u * body.instruction_count + 1u] = 0xf8040140u;
    memset(&sim, 0, sizeof(sim));
    sim.memory = memory, sim.memory_base = 0x1000u, sim.memory_words = 20;
    sim.sa[0] = 0x1000u, sim.sa[1] = 15;
    for (unsigned p = 1; p < 4; p++) {
        sim.invalid[p] = true;
        for (unsigned r = 0; r < 128; r++)
            sim.pixel[p].r[r] = 0x7fc00001u;
    }
    CHECK(sgx535_sim_run(&sim, code, body.instruction_count + 1u));
    CHECK(sim.pixel[0].r[body.color[0].number] == sgx535_sim_bits(8.5f));
    CHECK(sim.pixel[0].r[body.color[1].number] == sgx535_sim_bits(0.0f));
    CHECK(sim.pixel[0].r[body.color[2].number] == sgx535_sim_bits(0.0f));
    free(b);
}

/* A FETCH none of whose lanes is read, with a constant or a per-pixel index, costs nothing: the
 * program is the one without it, with no memory mask word either. */
static void unread_fetch(void)
{
    static struct sgx535_fs_program plain;
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {0};
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned dead = 0; dead < 3u; dead++) {
        struct sgx535_fs_program *p = dead ? &body : &plain;
        uint16_t x;
        b->n = 0;
        x = constf(b, 5.0f);
        if (dead == 1u)
            add(b, I(.op = SGX535_FS_FETCH, .comp = 1, .index = 12));
        if (dead == 2u)
            add(b, I(.op = SGX535_FS_FETCH, .src = {x}));
        outputs(b, x, x, x, x);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, p) == SGX535_FS_OK);
        if (!dead)
            continue;
        CHECK(p->instruction_count == plain.instruction_count && p->temps == plain.temps);
        CHECK(p->constant_count == plain.constant_count && p->constant_count == 2u);
        CHECK(!memcmp(p->words, plain.words, 8u * plain.instruction_count));
    }
    free(b);
}

/* ---- local memory (SGX535_FS_LOCAL_*) ---------------------------------------------------- */
#define LOCAL_STRIDE 32u /* bytes: eight dwords */

/* Values of every kind that only one another read: a varying, a uniform and a literal of their own,
 * arithmetic, a compare, a gradient, a read at a computed coordinate, a VAR's value. */
static void unread_values(struct builder *b)
{
    const uint16_t x = add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = 1)),
                   u = add(b, I(.op = SGX535_FS_UNIFORM, .index = 9)),
                   scaled = op2(b, SGX535_FS_MUL, x, u),
                   moved = add(b, I(.op = SGX535_FS_MAD, .src = {scaled, u, constf(b, 2.5f)})),
                   less = op2(b, SGX535_FS_SLT, moved, op1(b, SGX535_FS_RCP, scaled)),
                   chosen = add(b, I(.op = SGX535_FS_SEL, .src = {less, moved, scaled})),
                   slope = op1(b, SGX535_FS_DDX, chosen),
                   read =
                       add(b, I(.op = SGX535_FS_TEX, .index = 3, .dim = 2, .src = {chosen, slope})),
                   var = add(b, I(.op = SGX535_FS_LOAD, .index = 0)),
                   depth = add(b, I(.op = SGX535_FS_SYSTEM, .index = SGX535_FS_FRONT_FACING));
    op2(b, SGX535_FS_ADD, op2(b, SGX535_FS_MIN, var, depth),
        add(b, I(.op = SGX535_FS_TEXC, .comp = 2, .src = {read})));
}

/* Values nothing reads cost nothing, whatever their chains: with them in front, between, in a loop
 * and behind, the program is the same one, down to its iterations, constants, temporaries and
 * .skipinv. */
/* One step of work on X, Y and Z: its result, or whether it is left to the program. */
static bool step_of(uint8_t op, uint32_t x, uint32_t y, uint32_t z, uint32_t *result)
{
    const struct sgx535_fs_work w = {
        .inputs = 3, .steps = 1, .step = {{.op = op, .src = {0, 1, 2}}}};
    uint32_t value[SGX535_FS_MAX_INPUTS + SGX535_FS_MAX_STEPS] = {x, y, z};
    const bool done = sgx535_fs_compute(&w, value);
    *result = value[SGX535_FS_MAX_INPUTS];
    return done;
}
/* The draw's arithmetic against results of the USSE that are not the nearest F32, and the values
 * it leaves to the program. */
static void work_arithmetic(void)
{
    static const uint32_t rows[][4] = {
        /* x + 1.0 x y */
        {0x411b0c51, 0x3f800000, 0x38a31000, 0x411b0ca2},
        {0xc11ea202, 0x3f800000, 0xbabf3000, 0xc11ea7fb},
        {0xc1000000, 0x3f800000, 0x3a313040, 0xc0fffa77},
        {0x41000000, 0x3f800000, 0xb8170001, 0x40ffffb5},
        {0x4111a990, 0x3f800000, 0xbf9129a3, 0x40ff08b8},
        /* x y + 0 */
        {0xc0371763, 0x3e81c24b, 0, 0xbf399b7d},
        {0x406a5d81, 0x3efc2281, 0, 0x3fe6d3a1},
        {0xc01cb92b, 0x3eea3d83, 0, 0xbf8f66e9},
        {0x40471000, 0x3e8e4400, 0, 0x3f5d3f81},
        {0x415e0c7f, 0xc05323b3, 0, 0xc2372343},
        {0x4377a2df, 0xc1b86d00, 0, 0xc5b26680},
        {0x42c47688, 0xc323deaf, 0, 0xc67b84bc},
        /* x y + z, the last two of a product that the sum cancels; -0.0 keeps a zero */
        {0xc0145ab7, 0xc0055903, 0xbf7cf2ba, 0x4075de2c},
        {0xc11e3892, 0x3f800000, 0xba2d6080, 0xc11e3b47},
        {0xc01b5b40, 0xc0800000, 0x409d88bb, 0x416a1f9d},
        {0x80000000, 0x3f800000, 0x80000000, 0x80000000},
        {0x400b37ad, 0xc02883f3, 0x40b74896, 0},
        {0x402900e5, 0x4002e53f, 0xc0acd397, 0x35000000},
    };
    static const struct {
        uint8_t op;
        uint32_t x, y, result;
    } exact[] = {
        {SGX535_FS_MIN, 0xbf800000, 0x40000000, 0xbf800000},
        {SGX535_FS_MAX, 0xbf800000, 0x40000000, 0x40000000},
        {SGX535_FS_MIN, 0, 0x80000000, 0x80000000}, /* -0 is below +0 in either order */
        {SGX535_FS_MIN, 0x80000000, 0, 0x80000000},
        {SGX535_FS_MAX, 0, 0x80000000, 0},
        {SGX535_FS_MAX, 0x80000000, 0, 0},
        {SGX535_FS_MIN, 0, 0, 0},
        {SGX535_FS_MAX, 0x80000000, 0x80000000, 0x80000000},
        {SGX535_FS_MIN, 0xc0000000, 0xc0000000, 0xc0000000},
        {SGX535_FS_SLT, 0x3f800000, 0x40000000, 0x3f800000},
        {SGX535_FS_SLT, 0x80000000, 0, 0},
        {SGX535_FS_SGE, 0x80000000, 0, 0x3f800000},
        {SGX535_FS_SEQ, 0x80000000, 0, 0x3f800000},
        {SGX535_FS_SNE, 0x3f800000, 0x3f800001, 0x3f800000},
        {SGX535_FS_ADD, 0x3f800000, 0xbf800000, 0},
        {SGX535_FS_MOV, 0x7fc12345, 0, 0x7fc12345},
    };
    static const struct {
        uint8_t op;
        uint32_t x, y;
    } left[] = {
        {SGX535_FS_ADD, 1, 0x3f800000},          /* a denormal */
        {SGX535_FS_ADD, 0x7f800000, 0x3f800000}, /* an infinity */
        {SGX535_FS_MUL, 0x7fc00000, 0x3f800000}, /* a NaN */
        {SGX535_FS_MUL, 0x7f000000, 0x40000000}, /* a product too large */
        {SGX535_FS_MUL, 0x00800000, 0x3f000000}, /* and one too small */
        {SGX535_FS_ADD, 0x00800001, 0x80800000}, /* a difference that is a denormal */
        {SGX535_FS_SLT, 0x00800001, 0x00800000}, /* also where a test takes it */
        {SGX535_FS_SEL, 1, 0x3f800000},          /* a denormal chooses */
    };
    uint32_t r;
    for (unsigned k = 0; k < sizeof(rows) / sizeof(rows[0]); k++)
        CHECK(step_of(SGX535_FS_MAD, rows[k][0], rows[k][1], rows[k][2], &r) && r == rows[k][3]);
    for (unsigned k = 0; k < sizeof(exact) / sizeof(exact[0]); k++)
        CHECK(step_of(exact[k].op, exact[k].x, exact[k].y, 0, &r) && r == exact[k].result);
    for (unsigned k = 0; k < sizeof(left) / sizeof(left[0]); k++)
        CHECK(!step_of(left[k].op, left[k].x, left[k].y, 0, &r));
    /* a denormal that is only carried */
    CHECK(step_of(SGX535_FS_SEL, 0x3f800000, 1, 0, &r) && r == 1);
}
static bool takes_uniform(const struct sgx535_fs_program *p, uint32_t dword)
{
    for (uint32_t k = 1; k < p->constant_count; k++)
        if (p->constant[k].kind == SGX535_FS_CONSTANT_UNIFORM && p->constant[k].value == dword)
            return true;
    return false;
}
/* What key compute leaves to the draw: a sum of uniforms, the product of a MAD with a varying's
 * sum, nothing behind an RCP; and what stays a program's own: a discard's compare, a coordinate
 * that must stand beside another. */
static void work_plan(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    uint16_t u[72], x = add(b, I(.op = SGX535_FS_INPUT)),
                    y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
    for (unsigned k = 0; k < 4; k++)
        u[k] = add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)k));
    const uint16_t sum = add(b, I(.op = SGX535_FS_MAD, .src = {u[0], u[1], u[2]})),
                   red = op2(b, SGX535_FS_MUL, x, sum),
                   green = add(b, I(.op = SGX535_FS_MAD, .src = {u[1], u[2], y})),
                   blue = op2(b, SGX535_FS_ADD, op1(b, SGX535_FS_RCP, u[3]), u[1]),
                   low = op2(b, SGX535_FS_SLT, u[0], op2(b, SGX535_FS_MUL, u[1], constf(b, -8)));
    add(b, I(.op = SGX535_FS_KILL, .src = {low}));
    outputs(b, red, green, blue, x);
    CHECK(run("work plan", b->ir, b->n, &key, 40, seed) && !body.work.steps);
    const uint32_t whole = body.instruction_count;
    key.compute = 1;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    /* two instructions fewer in red and green, one in the discard */
    CHECK(body.work.steps == 3 && body.instruction_count <= whole - 3u);
    CHECK(body.work.step[0].sa && body.work.step[1].sa && body.work.step[2].sa);
    /* the product by itself, the sign of its zero with it */
    CHECK(body.work.input[body.work.step[1].src[2]].value == 0x80000000u);
    CHECK(!takes_uniform(&body, 2) && takes_uniform(&body, 1) && takes_uniform(&body, 3));
    /* words that a draw's texture forms want: the same program where it leaves them free */
    const uint32_t words = body.constant_count, fewer = body.instruction_count;
    key.reserved = (uint8_t)(SGX535_FS_BODY_CONSTANTS - words);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK && body.work.steps == 3 &&
          body.instruction_count == fewer);
    key.reserved = 0;

    /* a read at a varying and a step's result, in consecutive registers */
    b->n = 0, key.compute = 0;
    x = add(b, I(.op = SGX535_FS_INPUT));
    x = op2(b, SGX535_FS_MUL, x, x);
    for (unsigned k = 0; k < 2; k++)
        u[k] = add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)k));
    y = op2(b, SGX535_FS_MUL, u[0], u[1]);
    const uint16_t tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {x, y}));
    uint16_t c[4];
    for (unsigned k = 0; k < 4; k++)
        c[k] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex}));
    outputs(b, op2(b, SGX535_FS_ADD, c[0], y), c[1], c[2], c[3]);
    CHECK(run("work beside a coordinate", b->ir, b->n, &key, 40, seed));
    static struct sgx535_fs_program plain;
    plain = body, key.compute = 1;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK && body.work.steps == 1 &&
          body.instruction_count < plain.instruction_count);

    /* more results than optional constants have room for: the program as without the key */
    b->n = 0, key.compute = 0;
    x = add(b, I(.op = SGX535_FS_INPUT));
    for (unsigned k = 0; k < 72; k++)
        u[k] = add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)k));
    for (unsigned k = 0; k + 1u < 72; k++)
        x = add(b, I(.op = SGX535_FS_MAD, .src = {x, op2(b, SGX535_FS_ADD, u[k], u[k + 1u]), x}));
    outputs(b, x, x, x, x);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &plain) == SGX535_FS_OK);
    key.compute = 1;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK && !body.work.steps);
    CHECK(body.instruction_count == plain.instruction_count &&
          !memcmp(body.words, plain.words, 8u * plain.instruction_count));
    free(b);
}

static void unread_chains(void)
{
    static struct sgx535_fs_program plain;
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned dead = 0; dead < 2u; dead++) {
        struct sgx535_fs_program *p = dead ? &body : &plain;
        uint16_t c[2], read, x, more;
        b->n = 0;
        x = add(b, I(.op = SGX535_FS_INPUT, .index = 1));
        add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {x}));
        if (dead)
            unread_values(b);
        for (unsigned k = 0; k < 2; k++)
            c[k] = add(b, I(.op = SGX535_FS_INPUT, .comp = (uint8_t)k));
        read = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {c[0], c[1]}));
        if (dead)
            unread_values(b);
        add(b, I(.op = SGX535_FS_LOOP));
        x = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
        if (dead)
            unread_values(b);
        x = op2(b, SGX535_FS_ADD, x, constf(b, 1.0f));
        add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {x}));
        more = op2(b, SGX535_FS_SGE, x, add(b, I(.op = SGX535_FS_UNIFORM, .index = 1)));
        add(b, I(.op = SGX535_FS_IF, .src = {more}));
        add(b, I(.op = SGX535_FS_BREAK));
        add(b, I(.op = SGX535_FS_ENDIF));
        add(b, I(.op = SGX535_FS_ENDLOOP));
        x = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
        x = op2(b, SGX535_FS_MUL, x, add(b, I(.op = SGX535_FS_TEXC, .src = {read})));
        outputs(b, x, x, x, constf(b, 1.0f));
        if (dead)
            unread_values(b);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, p) == SGX535_FS_OK);
    }
    CHECK(!plain.uses_derivatives && plain.iteration_count == 2);
    CHECK(body.instruction_count == plain.instruction_count && body.temps == plain.temps &&
          body.constant_count == plain.constant_count && body.primary == plain.primary &&
          body.iteration_count == plain.iteration_count && !body.uses_derivatives);
    CHECK(!memcmp(body.words, plain.words, 8u * plain.instruction_count));
    CHECK(!memcmp(body.iteration, plain.iteration, sizeof(plain.iteration)));

    /* a read whose lanes only the alpha takes goes with them under key alpha_dead */
    for (unsigned dead = 0; dead < 2u; dead++) {
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT, .index = 1)),
                       y = op2(b, SGX535_FS_MUL, x, x),
                       t = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {y, x})),
                       a = add(b, I(.op = SGX535_FS_TEXC, .comp = 3, .src = {t})),
                       r = op1(b, SGX535_FS_EXP2, x);
        outputs(b, r, r, x, a);
        key.alpha_dead = dead != 0;
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        CHECK(printed(&body, "smp", NULL, NULL) == !dead && body.uses_derivatives == !dead);
    }
    key.alpha_dead = 0;

    /* so does one that only a product with a uniform of zero reads */
    for (unsigned dead = 0; dead < 2u; dead++) {
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT, .index = 1)),
                       y = op2(b, SGX535_FS_MUL, x, x),
                       t = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {y, x})),
                       c = add(b, I(.op = SGX535_FS_TEXC, .src = {t})),
                       r = add(b, I(.op = SGX535_FS_MAD,
                                    .src = {c, add(b, I(.op = SGX535_FS_UNIFORM)), y}));
        outputs(b, r, r, x, y);
        key.zero_uniforms = dead;
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        CHECK(printed(&body, "smp", NULL, NULL) == !dead);
    }
    free(b);
}

/* What compare OP (0 SLT, 1 SGE, 2 SEQ, 3 SNE) of A and B gives, by the difference that the USSE
 * tests: a denormal is a zero, inf - inf and what a NaN takes part in are NaN, which only != holds
 * for. MAYBE_INFINITE: two floats, whose == and != drop that NaN. */
static bool compared(unsigned op, bool maybe_infinite, uint32_t x, uint32_t y)
{
    const float a = f32(x & 0x7f800000u ? x : x & 0x80000000u),
                b = f32(y & 0x7f800000u ? y : y & 0x80000000u), d = a - b;
    return op == 0   ? d < 0.0f
           : op == 1 ? d >= 0.0f
                     : (d == 0.0f || (maybe_infinite && d != d)) == (op == 2);
}
/* Every compare of the values a USSE number can have, from a PA register, a temporary, a uniform or
 * against 0.0, with and without modifiers, by each of its readers: the number 1.0 or 0.0, a select
 * with the arms either way, by movc or by predicated moves, a branch and a discard, alone and
 * together. */
static void conditions(void)
{
    enum { NUMBER = 1, SELECT = 2, BRANCH = 4, DISCARD = 8, ROW = 16, ALL = 18 };
    enum { PRIMARY, TEMPORARY, UNIFORM, NOUGHT, PLACES };
    static const struct sgx535_fs_epilogue_key opaque = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                         .colormask = 15};
    static const uint32_t bits[] = {0,           0x80000000u, 1u,          0x807fffffu,
                                    0x00800000u, 0x80800000u, 0x3f800000u, 0xbf800000u,
                                    0x3f800001u, 0x7f7fffffu, 0xff7fffffu, 0x7f800000u,
                                    0xff800000u, 0x7fffffffu, 0xffc00000u, 0x40a00000u};
    const unsigned count = sizeof(bits) / sizeof(bits[0]);
    const struct sgx535_fs_key key = key4();
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    for (unsigned form = 0; b && form < ALL * PLACES * PLACES * 4u * 4u; form++) {
        const unsigned readers = form % ALL == 17u   ? ROW | 15u
                                 : form % ALL == 16u ? ROW | SELECT
                                                     : form % ALL,
                       op = form / ALL % 4u, mods = form / ALL / 4u % 4u,
                       place[2] = {form / ALL / 16u % PLACES, form / ALL / 16u / PLACES};
        uint16_t side[2];
        const uint8_t mod[2] = {mods & 1u ? SGX535_USE_NEG : 0, mods & 2u ? SGX535_USE_ABS : 0};
        b->n = 0;
        const uint16_t one = constf(b, 1.0f), zero = constf(b, 0.0f);
        for (unsigned k = 0; k < 2; k++) {
            side[k] = place[k] == NOUGHT ? zero
                      : place[k] == UNIFORM
                          ? add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)k))
                          : add(b, I(.op = SGX535_FS_INPUT, .comp = (uint8_t)k));
            if (place[k] == TEMPORARY)
                side[k] = op1(b, SGX535_FS_MOV, side[k]);
        }
        const uint16_t c = add(b, I(.op = (uint8_t)(SGX535_FS_SLT + op), .mod = {mod[0], mod[1]},
                                    .src = {side[0], side[1]}));
        uint16_t yes = one, no = zero, path = one;
        if (readers & ROW) {
            /* a dying temporary and a negated arm: predicated moves */
            const uint16_t kept[2] = {op2(b, SGX535_FS_MUL, one, one),
                                      op2(b, SGX535_FS_MUL, one, one)};
            yes = add(b, I(.op = SGX535_FS_SEL, .mod = {0, 0, SGX535_USE_NEG},
                           .src = {c, kept[0], zero}));
            no = add(b,
                     I(.op = SGX535_FS_SEL, .mod = {0, SGX535_USE_NEG}, .src = {c, zero, kept[1]}));
        } else if (readers & SELECT)
            yes = add(b, I(.op = SGX535_FS_SEL, .src = {c, one, zero})),
            no = add(b, I(.op = SGX535_FS_SEL, .src = {c, zero, one}));
        if (readers & BRANCH) {
            add(b, I(.op = SGX535_FS_STORE, .src = {zero}));
            add(b, I(.op = SGX535_FS_IF, .src = {c}));
            add(b, I(.op = SGX535_FS_STORE, .src = {one}));
            add(b, I(.op = SGX535_FS_ENDIF));
            path = add(b, I(.op = SGX535_FS_LOAD));
        }
        /* a sole discard would be the compare's own test (kill_pass): two behind it that discard
         * nothing, by a uniform and by a compare, leave its verdict */
        const uint16_t never[] = {c, add(b, I(.op = SGX535_FS_UNIFORM, .index = 2)),
                                  op2(b, SGX535_FS_SLT, op2(b, SGX535_FS_MUL, one, one), zero)};
        for (unsigned k = 0; readers & DISCARD && k < 3; k++)
            add(b, I(.op = SGX535_FS_KILL, .src = {never[k]}));
        outputs(b, readers & NUMBER ? c : one, yes, no, path);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK &&
              sgx535_fs_link(&body, &opaque, &variant) == SGX535_FS_OK);
        /* the pixels of a task branch alike */
        const unsigned lanes = readers & BRANCH ? 1 : 4;
        for (unsigned pair = 0; pair < count * count; pair += lanes) {
            struct inputs in = {.height = 64.0f, .ysign = 1.0f};
            struct sgx535_sim sim;
            const uint32_t uniform[2] = {bits[pair / count], bits[pair / lanes % count]};
            in.uniform[0] = uniform[0], in.uniform[1] = uniform[1];
            for (unsigned p = 0; p < 4; p++)
                in.varying[p][0][0] = f32(bits[(pair + p % lanes) / count]),
                in.varying[p][0][1] = f32(bits[(pair + p % lanes) % count]);
            load(&sim, &key, &in);
            CHECK(run_variant(&sim));
            for (unsigned p = 0; p < 4; p++) {
                const uint32_t from[2] = {bits[(pair + p % lanes) / count],
                                          bits[(pair + p % lanes) % count]};
                uint32_t x[2];
                for (unsigned k = 0; k < 2; k++)
                    x[k] = place[k] == NOUGHT ? 0 : place[k] == UNIFORM ? uniform[k] : from[k];
                x[0] ^= mods & 1u ? 0x80000000u : 0, x[1] &= mods & 2u ? 0x7fffffffu : ~0u;
                const bool holds =
                    compared(op, place[0] != NOUGHT && place[1] != NOUGHT, x[0], x[1]);
                const uint32_t want = (readers & NUMBER && !holds ? 0 : 0xff0000u) |
                                      (readers & SELECT && !holds ? 0 : 0xff00u) |
                                      (readers & SELECT ? holds ? 0 : 0xffu : 0) |
                                      (readers & BRANCH && !holds ? 0 : 0xff000000u);
                const bool gone = readers & DISCARD && holds;
                CHECK(sim.pixel[p].discarded == gone && (gone || sim.pixel[p].o[0] == want));
            }
        }
    }
    free(b);
}

/* A condition in a constant register that selects inside flow read: one copy behind its definition,
 * which every reader finds, whichever way the program goes. */
static void condition_in_flow(unsigned *seed)
{
    enum { ARMS, ROUNDS, LOOPS, PLACES };
    const struct sgx535_fs_key key = key4();
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    for (unsigned form = 0; b && form < PLACES * 2u; form++) {
        const unsigned place = form % PLACES, selects = 1u + form / PLACES;
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                       y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)), zero = constf(b, 0.0f),
                       one = constf(b, 1.0f),
                       last = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
        const struct sgx535_fs_instruction flag =
            I(.op = SGX535_FS_UNIFORM, .index = 61, .comp = 2);
        uint16_t c = place == LOOPS ? 0 : add(b, flag);
        for (unsigned k = 0; k < 2; k++)
            add(b, I(.op = SGX535_FS_STORE, .index = (uint16_t)k, .src = {k ? y : x}));
        /* LOOPS: a loop that loads the flag and two that read it, the first of which may leave before
         * it does; else one loop or none */
        for (unsigned part = 0; part < (place == LOOPS ? 3u : place == ROUNDS ? 1u : 2u); part++) {
            uint16_t i = zero;
            if (place == ARMS)
                add(b, part
                           ? I(.op = SGX535_FS_ELSE)
                           : I(.op = SGX535_FS_IF,
                               .src = {op2(b, SGX535_FS_SLT,
                                           add(b, I(.op = SGX535_FS_UNIFORM, .index = 1)), zero)}));
            else {
                add(b, I(.op = SGX535_FS_STORE, .index = 2, .src = {zero}));
                add(b, I(.op = SGX535_FS_LOOP));
                i = add(b, I(.op = SGX535_FS_LOAD, .index = 2));
                if (place == LOOPS && !part)
                    c = add(b, flag);
                add(b, I(.op = SGX535_FS_IF,
                         .src = {op2(b, SGX535_FS_SGE, i, part == 1 ? zero : last)}));
                add(b, I(.op = SGX535_FS_BREAK));
                add(b, I(.op = SGX535_FS_ENDIF));
            }
            for (unsigned k = 0; k < selects && (place != LOOPS || part); k++) {
                const uint16_t v = add(b, I(.op = SGX535_FS_LOAD, .index = (uint16_t)k));
                add(b, I(.op = SGX535_FS_STORE, .index = (uint16_t)k,
                         .src = {add(b, I(.op = SGX535_FS_SEL, .src = {c, part ? x : y, v}))}));
            }
            if (place != ARMS) {
                add(b,
                    I(.op = SGX535_FS_STORE, .index = 2, .src = {op2(b, SGX535_FS_ADD, i, one)}));
                add(b, I(.op = SGX535_FS_ENDLOOP));
            }
        }
        if (place == ARMS)
            add(b, I(.op = SGX535_FS_ENDIF));
        outputs(b, add(b, I(.op = SGX535_FS_LOAD)), add(b, I(.op = SGX535_FS_LOAD, .index = 1)),
                zero, one);
        CHECK(run("condition in flow", b->ir, b->n, &key, 64, seed));
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        unsigned copies = 0;
        for (uint32_t w = 0; w < body.instruction_count; w++) {
            char text[160];
            CHECK(sgx535_sim_text(body.words[2u * w], body.words[2u * w + 1u], text, sizeof(text)));
            copies += strncmp(text, "mov", 3) == 0 && strstr(text, " sa") != NULL;
        }
        CHECK(copies == 1u);
    }
    free(b);
}

/* Rows of predicated moves by one condition on either side of what gives p0 another value: an arm
 * that need not run, and a texel's channel that the program decodes. */
static void condition_held(unsigned *seed)
{
    struct sgx535_fs_key key = key4();
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    key.sampler[0] = (struct sgx535_fs_sampler){.result = SGX535_FS_RESULT_U16X4,
                                                .storage = SGX535_FS_RESULT_U8X4,
                                                .decode = SGX535_FS_DECODE_ALWAYS};
    for (unsigned texel = 0; b && texel < 2; texel++) {
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                       y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)), half = constf(b, 0.5f),
                       flag = add(b, I(.op = SGX535_FS_UNIFORM, .index = 61, .comp = 2)),
                       read = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {x, y}));
        uint16_t pick[2], channel = half;
        add(b, I(.op = SGX535_FS_STORE, .src = {x}));
        for (unsigned row = 0; row < 2; row++) {
            const bool arm = !texel && !row;
            if (arm)
                add(b, I(.op = SGX535_FS_IF,
                         .src = {op2(b, SGX535_FS_SLT, add(b, I(.op = SGX535_FS_UNIFORM)),
                                     constf(b, 0.0f))}));
            pick[row] = add(b, I(.op = SGX535_FS_SEL, .mod = {0, 0, SGX535_USE_NEG},
                                 .src = {flag, op2(b, SGX535_FS_MUL, row ? y : x, half), y}));
            if (arm) {
                add(b, I(.op = SGX535_FS_STORE, .src = {pick[row]}));
                add(b, I(.op = SGX535_FS_ENDIF));
            }
            if (texel && !row)
                /* 1.0 whether decoded, as in the program, or not, as in the interpreter */
                channel = op2(b, SGX535_FS_MAX, add(b, I(.op = SGX535_FS_TEXC, .src = {read})),
                              constf(b, 1.0f));
        }
        outputs(b, texel ? pick[0] : add(b, I(.op = SGX535_FS_LOAD)), pick[1], channel, half);
        CHECK(run("condition held", b->ir, b->n, &key, 64, seed));
    }
    free(b);
}

/* The instructions that a compare and its readers take. */
static void condition_words(unsigned *seed)
{
    enum { X, Y, NOUGHT, UNIFORM, OTHER, FLAG };
    static const struct {
        uint8_t op, a, mod, b; /* the condition: a compare, or MOV for the value A itself */
        uint8_t number, selects, arms, kept, kills, branches;
        unsigned instructions;
    } forms[] = {
        /* the difference and the movc */
        {SGX535_FS_SLT, X, 0, Y, .number = 1, .instructions = 2},
        {SGX535_FS_SEQ, X, 0, Y, .number = 1, .instructions = 3},
        {SGX535_FS_SLT, X, 0, Y, .selects = 1, .instructions = 2},
        {SGX535_FS_SLT, X, 0, Y, .selects = 3, .instructions = 4},
        /* against 0.0 the operand is the difference, where its sign fits */
        {SGX535_FS_SLT, X, 0, NOUGHT, .number = 1, .instructions = 1},
        {SGX535_FS_SGE, X, 0, NOUGHT, .selects = 1, .instructions = 1},
        {SGX535_FS_SGE, X, SGX535_USE_NEG, NOUGHT, .selects = 1, .instructions = 2},
        {SGX535_FS_SNE, X, SGX535_USE_NEG, NOUGHT, .selects = 2, .instructions = 2},
        {SGX535_FS_SLT, NOUGHT, 0, X, .selects = 1, .instructions = 2},
        /* a negated arm is a copy; with two of them, the test and two predicated moves */
        {SGX535_FS_SLT, X, 0, Y, .selects = 1, .arms = 1, .instructions = 3},
        {SGX535_FS_SLT, X, 0, Y, .selects = 1, .arms = 3, .instructions = 3},
        /* where the plain arm's temporary dies: its product, one test of the operands and a predicated
         * move each */
        {SGX535_FS_SLT, X, 0, Y, .selects = 1, .arms = 2, .kept = 1, .instructions = 3},
        {SGX535_FS_SLT, X, 0, Y, .selects = 3, .arms = 2, .kept = 1, .instructions = 7},
        {SGX535_FS_SGE, X, 0, NOUGHT, .selects = 3, .arms = 2, .kept = 1, .instructions = 7},
        {SGX535_FS_MOV, FLAG, 0, 0, .selects = 3, .arms = 2, .kept = 1, .instructions = 7},
        {SGX535_FS_MOV, FLAG, 0, 0, .selects = 3, .kept = 1, .instructions = 7},
        /* == tests its difference, of two instructions */
        {SGX535_FS_SEQ, X, 0, Y, .selects = 2, .arms = 2, .kept = 1, .instructions = 7},
        /* the difference stays for a movc and for the number */
        {SGX535_FS_SLT, X, 0, Y, .selects = 3, .kept = 1, .instructions = 7},
        {SGX535_FS_SLT, X, 0, Y, .number = 1, .selects = 3, .arms = 2, .kept = 1,
         .instructions = 9},
        /* the branch takes the test of the row: a store in front, the branch, a store in the arm */
        {SGX535_FS_SLT, UNIFORM, 0, OTHER, .selects = 1, .arms = 2, .kept = 1, .branches = 1,
         .instructions = 6},
        /* a uniform is copied to a temporary for all its selects */
        {SGX535_FS_MOV, FLAG, 0, 0, .selects = 1, .instructions = 2},
        {SGX535_FS_MOV, FLAG, 0, 0, .selects = 3, .instructions = 4},
        /* the flag's 0.0, and a movc for each discard */
        {SGX535_FS_SLT, X, 0, Y, .kills = 2, .instructions = 4},
        /* the store in front, the test, the branch and the store in the arm */
        {SGX535_FS_SLT, UNIFORM, 0, OTHER, .branches = 1, .instructions = 4},
        /* two branches test the one difference of an ==, a uniform's copy and two instructions */
        {SGX535_FS_SEQ, UNIFORM, 0, OTHER, .branches = 2, .instructions = 11},
        /* and a copy of a uniform, which the difference takes no two of */
        {SGX535_FS_SLT, UNIFORM, 0, OTHER, .selects = 1, .branches = 1, .instructions = 7},
    };
    const struct sgx535_fs_key key = key4();
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    for (unsigned f = 0; b && f < sizeof(forms) / sizeof(forms[0]); f++) {
        b->n = 0;
        const uint16_t from[] = {[X] = add(b, I(.op = SGX535_FS_INPUT)),
                                 [Y] = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                                 [NOUGHT] = constf(b, 0.0f),
                                 [UNIFORM] = add(b, I(.op = SGX535_FS_UNIFORM)),
                                 [OTHER] = add(b, I(.op = SGX535_FS_UNIFORM, .index = 1)),
                                 [FLAG] =
                                     add(b, I(.op = SGX535_FS_UNIFORM, .index = 61, .comp = 2))};
        const uint16_t z = add(b, I(.op = SGX535_FS_INPUT, .comp = 2)),
                       w = add(b, I(.op = SGX535_FS_INPUT, .comp = 3)), half = constf(b, 0.5f),
                       c = forms[f].op == SGX535_FS_MOV
                               ? from[forms[f].a]
                               : add(b, I(.op = forms[f].op, .mod = {forms[f].mod},
                                          .src = {from[forms[f].a], from[forms[f].b]}));
        uint16_t out[4] = {forms[f].number ? c : half, half, half, half};
        uint16_t arm[3] = {z, z, z};
        for (unsigned k = 0; forms[f].kept && k < forms[f].selects; k++)
            arm[k] = op2(b, SGX535_FS_MUL, z, k == 1 ? w : from[k]);
        for (unsigned k = 0; k < forms[f].selects; k++)
            out[1u + k] = add(b, I(.op = SGX535_FS_SEL,
                                   .mod = {0, forms[f].arms & 1u ? SGX535_USE_NEG : 0,
                                           forms[f].arms & 2u ? SGX535_USE_NEG : 0},
                                   .src = {c, arm[k], w}));
        for (unsigned k = 0; k < forms[f].kills; k++)
            add(b, I(.op = SGX535_FS_KILL, .src = {c}));
        for (unsigned k = 0; k < forms[f].branches; k++) {
            add(b, I(.op = SGX535_FS_STORE, .src = {z}));
            add(b, I(.op = SGX535_FS_IF, .src = {c}));
            add(b, I(.op = SGX535_FS_STORE, .src = {w}));
            add(b, I(.op = SGX535_FS_ENDIF));
            out[0] = add(b, I(.op = SGX535_FS_LOAD));
        }
        outputs(b, out[0], out[1], out[2], out[3]);
        CHECK(run("condition words", b->ir, b->n, &key, 32, seed));
        if (body.instruction_count != forms[f].instructions)
            fprintf(stderr, "condition %u: %u instructions\n", f, body.instruction_count);
        CHECK(body.instruction_count == forms[f].instructions);
    }
    free(b);
}

/* A condition that is read far behind its compare: what is tested there, the compare's difference,
 * its operand or both operands, keeps its temporary past the values made in between, past a STORE
 * to the variable it was loaded from, through a loop's rounds and behind an arm that did not run. */
static void condition_lifetime(unsigned *seed)
{
    enum { APART, STORED, ARM, ROUNDS, ROUND_STORED, PLACES };
    const struct sgx535_fs_key key = key4();
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    /* the condition: a compare with 0.0, with another value, or a Boolean uniform; its readers: a
     * movc, a branch, or predicated moves */
    for (unsigned form = 0; b && form < PLACES * 3u * 3u; form++) {
        const unsigned place = form % PLACES, kind = form / PLACES % 3u;
        const bool branch = form / PLACES / 3u == 1u;
        const uint8_t row = form / PLACES / 3u == 2u ? SGX535_USE_NEG : 0;
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                       y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)), half = constf(b, 0.5f),
                       zero = constf(b, 0.0f), one = constf(b, 1.0f),
                       last = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60)),
                       flag = add(b, I(.op = SGX535_FS_UNIFORM, .index = 61, .comp = 2)),
                       /* a task's pixels branch alike */
            from = branch ? add(b, I(.op = SGX535_FS_UNIFORM)) : x,
                       other = add(b, I(.op = SGX535_FS_UNIFORM, .index = 1)),
                       made = op2(b, SGX535_FS_ADD, from,
                                  x == from ? half : op2(b, SGX535_FS_MUL, other, half));
        uint16_t a = made, i = zero;
        add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {y}));
        add(b, I(.op = SGX535_FS_STORE, .index = 2, .src = {made}));
        add(b, I(.op = SGX535_FS_STORE, .index = 3, .src = {zero}));
        if (place == STORED)
            a = add(b, I(.op = SGX535_FS_LOAD, .index = 2));
        if (place == ROUND_STORED) {
            add(b, I(.op = SGX535_FS_LOOP));
            i = add(b, I(.op = SGX535_FS_LOAD, .index = 3));
            a = add(b, I(.op = SGX535_FS_LOAD, .index = 2));
        }
        const uint16_t c = kind == 2
                               ? flag
                               : op2(b, SGX535_FS_SLT, a,
                                     kind ? op2(b, SGX535_FS_MUL, branch ? other : y, half) : zero);
        if (place == ROUNDS) {
            add(b, I(.op = SGX535_FS_LOOP));
            i = add(b, I(.op = SGX535_FS_LOAD, .index = 3));
        }
        if (place == ARM) {
            add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SLT, other, zero)}));
            add(b, I(.op = SGX535_FS_STORE, .index = 1,
                     .src = {add(b, I(.op = SGX535_FS_SEL, .src = {c, half, y}))}));
            add(b, I(.op = SGX535_FS_ENDIF));
        }
        uint16_t busy = from;
        for (unsigned k = 0; k < 6; k++)
            busy = op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_ADD, busy, half), half);
        if (place == STORED || place == ROUND_STORED)
            add(b, I(.op = SGX535_FS_STORE, .index = 2, .src = {busy}));
        uint16_t v = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
        if (branch) {
            add(b, I(.op = SGX535_FS_IF, .src = {c}));
            add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {op2(b, SGX535_FS_ADD, v, busy)}));
            add(b, I(.op = SGX535_FS_ENDIF));
        } else {
            const uint16_t sum = op2(b, SGX535_FS_ADD, v, busy);
            const uint16_t pick = add(
                               b, I(.op = SGX535_FS_SEL, .mod = {0, 0, row}, .src = {c, sum, v})),
                           other_sum = op2(b, SGX535_FS_ADD, pick, half),
                           next = add(b, I(.op = SGX535_FS_SEL, .mod = {0, 0, row},
                                           .src = {c, row ? other_sum : pick, half}));
            add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {op2(b, SGX535_FS_MUL, pick, one)}));
            add(b, I(.op = SGX535_FS_STORE, .index = 4, .src = {next}));
        }
        if (place >= ROUNDS) {
            add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, i, last)}));
            add(b, I(.op = SGX535_FS_BREAK));
            add(b, I(.op = SGX535_FS_ENDIF));
            add(b, I(.op = SGX535_FS_STORE, .index = 3, .src = {op2(b, SGX535_FS_ADD, i, one)}));
            add(b, I(.op = SGX535_FS_ENDLOOP));
        }
        v = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
        outputs(b, v, branch ? half : add(b, I(.op = SGX535_FS_LOAD, .index = 4)),
                op2(b, SGX535_FS_MUL, made, half), one);
        CHECK(run("condition lifetime", b->ir, b->n, &key, 64, seed));
    }
    free(b);
}

/* A select takes the register of an arm that nothing reads later, and only of such a one. */
static void select_in_place(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    const struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    /* bit 0: the first arm is read later; 1: the second one is; 2, 3: the arm is negated; 4: the
     * arms and the condition stand before a loop that selects in each round */
    for (unsigned form = 0; form < 32; form++) {
        const bool later[2] = {form & 1u, form & 2u}, loop = form & 16u;
        const uint8_t mod[2] = {form & 4u ? SGX535_USE_NEG : 0, form & 8u ? SGX535_USE_NEG : 0};
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                       y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)), half = constf(b, 0.5f),
                       arm[2] = {op2(b, SGX535_FS_MUL, x, half), op2(b, SGX535_FS_ADD, y, half)};
        if (loop) {
            add(b, I(.op = SGX535_FS_STORE, .src = {constf(b, 0.0f)}));
            add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {x}));
            add(b, I(.op = SGX535_FS_LOOP));
        }
        const uint16_t i = loop ? add(b, I(.op = SGX535_FS_LOAD)) : x,
                       v = loop ? add(b, I(.op = SGX535_FS_LOAD, .index = 1)) : y;
        uint16_t pick = add(b, I(.op = SGX535_FS_SEL, .mod = {0, mod[0], mod[1]},
                                 .src = {op2(b, SGX535_FS_SLT, v, half), arm[0], arm[1]}));
        if (loop) {
            add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {op2(b, SGX535_FS_ADD, v, pick)}));
            add(b, I(.op = SGX535_FS_IF,
                     .src = {op2(b, SGX535_FS_SGE, i,
                                 add(b, I(.op = SGX535_FS_UNIFORM, .index = 60)))}));
            add(b, I(.op = SGX535_FS_BREAK));
            add(b, I(.op = SGX535_FS_ENDIF));
            add(b, I(.op = SGX535_FS_STORE, .src = {op2(b, SGX535_FS_ADD, i, constf(b, 1.0f))}));
            add(b, I(.op = SGX535_FS_ENDLOOP));
            pick = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
        }
        outputs(b, pick, later[0] ? arm[0] : half, later[1] ? arm[1] : half, half);
        CHECK(run("select in place", b->ir, b->n, &key, 32, seed));
        /* the arms, the compare's difference, the movc and a copy for a negated arm; or the arms, the
         * test and a predicated move for each arm that does not already stand in its place */
        const unsigned negated = (mod[0] ? 1u : 0u) + (mod[1] ? 1u : 0u);
        const bool kept = negated == 1u && !later[mod[0] ? 1 : 0];
        if (!loop)
            CHECK(body.instruction_count == 4u + (negated && !kept) &&
                  body.temps == (kept           ? 2u
                                 : negated == 1 ? 4u
                                                : 3u + (!negated && later[0] && later[1])));
    }
    free(b);
}

/* Selects by a Boolean uniform with fewer and fewer free temporaries: a movc takes the condition from
 * one, and where the last is gone predicated moves test the constant register. */
static void selects_short_of_temporaries(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    const struct sgx535_fs_key key = key4();
    unsigned refused = 0;
    CHECK(b != NULL);
    sgx535_fs_no_spill = true;
    for (unsigned live = SGX535_FS_TEMPS - 8u; b && live <= SGX535_FS_TEMPS; live++) {
        uint16_t kept[SGX535_FS_TEMPS], pick[3];
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                       flag = add(b, I(.op = SGX535_FS_UNIFORM, .index = 61, .comp = 2));
        for (unsigned k = 0; k < live; k++)
            kept[k] = op2(b, SGX535_FS_ADD, x,
                          add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(k % 48u))));
        for (unsigned k = 0; k < 3; k++)
            pick[k] = add(b, I(.op = SGX535_FS_SEL, .src = {flag, kept[k], kept[3u + k]}));
        uint16_t sum = kept[0];
        for (unsigned k = 1; k < live; k++)
            sum = op2(b, SGX535_FS_ADD, sum, kept[k]);
        outputs(b, add(b, I(.op = SGX535_FS_SEL, .src = {flag, pick[0], pick[1]})), pick[1],
                pick[2], op1(b, SGX535_FS_FRACT, sum));
        if (sgx535_fs_compile(b->ir, b->n, &key, &body) != SGX535_FS_OK) {
            refused++;
            continue;
        }
        /* beside them the three results, the sum's next term and the condition */
        const bool room = live + 5u <= SGX535_FS_TEMPS;
        CHECK(body.temps == live + 4u + room &&
              printed(&body, "movc", NULL, NULL) == (room ? 4u : 0));
        CHECK(!refused && run("selects short of temporaries", b->ir, b->n, &key, 8, seed));
    }
    CHECK(refused == 4u);
    sgx535_fs_no_spill = false;
    free(b);
}

/* A colour of one byte instruction, whose uniform takes a word of its own, beside a discard that
 * leaves no word for it and few temporaries. The F32 body that starts anew then has the predicated
 * moves of the form it stands for: with conditional ones it has too few temporaries. */
static void predicated_moves_of_a_restart(void)
{
    enum { LIVE = SGX535_FS_TEMPS - 3, LAST = 126 };
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    key.sampler[0].result = SGX535_FS_RESULT_U8X4;
    key.unorm_uniform = 1, key.unorm_channels = 0xf;
    sgx535_fs_no_spill = true;
    for (unsigned words = LAST - 4u; b && words <= LAST + 1u; words++) {
        uint16_t kept[LIVE], pick[3], colour[4];
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                       y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                       flag = add(b, I(.op = SGX535_FS_UNIFORM, .index = 200, .comp = 2)),
                       tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {x, y}));
        for (unsigned k = 0; k < LIVE; k++)
            kept[k] =
                op2(b, SGX535_FS_ADD, x, add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)k)));
        for (unsigned k = 0; k < 3; k++)
            pick[k] = add(b, I(.op = SGX535_FS_SEL, .src = {flag, kept[k], kept[3u + k]}));
        uint16_t sum = add(b, I(.op = SGX535_FS_SEL, .src = {flag, pick[0], pick[1]}));
        sum = op2(b, SGX535_FS_ADD, sum, pick[2]);
        for (unsigned k = 0; k < words; k++)
            sum =
                op2(b, SGX535_FS_ADD, sum,
                    k < LIVE ? kept[k] : add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)k)));
        add(b, I(.op = SGX535_FS_KILL, .src = {op2(b, SGX535_FS_SLT, sum, y)}));
        for (unsigned k = 0; k < 4; k++)
            colour[k] = op2(b, SGX535_FS_MUL,
                            add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex})),
                            add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)k)));
        outputs(b, colour[0], colour[1], colour[2], colour[3]);
        const bool ok = sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK;
        CHECK(ok == (words <= LAST) && (ok || !strcmp(body.reason, "constants")));
        if (ok)
            CHECK(!printed(&body, "movc", NULL, NULL) &&
                  body.color_form == (words < LAST ? SGX535_FS_COLOR_WORD : SGX535_FS_COLOR_FLOAT));
    }
    sgx535_fs_no_spill = false;
    free(b);
}

/* A program with as many values as there is room for, a read's among them, that only the form with
 * coordinates in pairs and without conditional moves has the temporaries for. */
static void last_form_of_temporaries(unsigned *seed)
{
    enum { STEPS = 60 };
    struct builder *b = calloc(1, sizeof(*b));
    const struct sgx535_fs_key key = key4();
    unsigned dice = 15541;
    uint16_t kept[SGX535_FS_TEMPS];
    CHECK(b != NULL);
    if (!b)
        return;
    const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                   y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
    const unsigned live = 59u + (unsigned)rnd(&dice) % 5u;
    for (unsigned k = 0; k < live; k++)
        kept[k] = op2(b, SGX535_FS_ADD, x,
                      add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(k % 48u))));
    uint16_t less = op2(b, SGX535_FS_SLT, x, y);
    for (unsigned step = 0; step < STEPS; step++) {
        const unsigned one = (unsigned)rnd(&dice) % live, two = (unsigned)rnd(&dice) % live,
                       to = (unsigned)rnd(&dice) % live, way = (unsigned)rnd(&dice) % 5u;
        if (way == 0) {
            kept[to] = op2(b, SGX535_FS_MUL, kept[one], kept[two]);
        } else if (way == 1u) {
            const uint8_t mod = rnd(&dice) % 2 ? SGX535_USE_NEG : 0;
            kept[to] = add(
                b, I(.op = SGX535_FS_SEL, .mod = {0, 0, mod}, .src = {less, kept[one], kept[two]}));
        } else if (way == 2u) {
            less = op2(b, SGX535_FS_SLT, kept[one], kept[two]);
        } else {
            const uint16_t u = op2(b, SGX535_FS_MUL, kept[one], x),
                           v = rnd(&dice) % 2 ? kept[two] : op2(b, SGX535_FS_MUL, kept[two], y),
                           read = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {u, v}));
            const unsigned lanes = 1u + (unsigned)rnd(&dice) % 15u;
            for (unsigned c = 0; c < 4; c++)
                if (lanes >> c & 1u)
                    kept[(to + c * 7u) % live] =
                        add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)c, .src = {read}));
        }
    }
    uint16_t sum = kept[0];
    for (unsigned k = 1; k < live; k++)
        sum = op2(b, SGX535_FS_ADD, sum, kept[k]);
    outputs(b, sum, sum, sum, sum);
    sgx535_fs_no_spill = true;
    CHECK(run("last form of temporaries", b->ir, b->n, &key, 8, seed));
    sgx535_fs_no_spill = false;
    free(b);
}

/* A read of two coordinates that the shader computes: the values are made side by side and the read
 * takes them there. A wrap in USE starts from the coordinate itself. */
static void coordinates_in_place(unsigned *seed)
{
    enum {
        UPPER_FIRST = 1,
        APART = 2,
        LATER = 4,
        SHARED = 8,
        ROUNDS = 16,
        SELECTED = 32,
        FORMS = 64
    };
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned form = 0; form < FORMS; form++) {
        uint16_t c[2], t[2] = {0};
        b->n = 0;
        const uint16_t half = constf(b, 0.5f), one = constf(b, 1.0f),
                       x[2] = {add(b, I(.op = SGX535_FS_INPUT)),
                               add(b, I(.op = SGX535_FS_INPUT, .comp = 1))};
        uint16_t sum = x[0];
        if (form & ROUNDS) {
            add(b, I(.op = SGX535_FS_STORE, .src = {constf(b, 0.0f)}));
            add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {x[0]}));
            add(b, I(.op = SGX535_FS_LOOP));
            sum = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
        }
        for (unsigned n = 0; n < 2; n++) {
            const unsigned k = form & UPPER_FIRST ? 1u - n : n;
            c[k] = form & SELECTED && k
                       ? add(b, I(.op = SGX535_FS_SEL,
                                  .src = {op2(b, SGX535_FS_SLT, x[0], x[1]),
                                          op2(b, SGX535_FS_MUL, x[0], x[1]), x[k]}))
                       : add(b, I(.op = SGX535_FS_MAD, .src = {x[k], half, half}));
            for (unsigned apart = 0; !n && form & APART && apart < 30; apart++)
                sum = op2(b, SGX535_FS_ADD, sum, half);
        }
        for (unsigned r = 0; r < (form & SHARED ? 2u : 1u); r++) {
            const uint16_t v = r ? op2(b, SGX535_FS_ADD, c[1], half) : c[1],
                           tex = add(
                               b, I(.op = SGX535_FS_TEX, .index = 3, .dim = 2, .src = {c[0], v}));
            t[r] = add(b, I(.op = SGX535_FS_TEXC, .comp = 1, .src = {tex}));
        }
        if (form & LATER)
            sum = op2(b, SGX535_FS_ADD, sum, op2(b, SGX535_FS_MUL, c[0], c[1]));
        sum = op2(b, SGX535_FS_ADD, sum, t[0]);
        if (form & SHARED)
            sum = op2(b, SGX535_FS_ADD, sum, t[1]);
        if (form & ROUNDS) {
            const uint16_t i = add(b, I(.op = SGX535_FS_LOAD));
            add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {sum}));
            add(b, I(.op = SGX535_FS_IF,
                     .src = {op2(b, SGX535_FS_SGE, i,
                                 add(b, I(.op = SGX535_FS_UNIFORM, .index = 60)))}));
            add(b, I(.op = SGX535_FS_BREAK));
            add(b, I(.op = SGX535_FS_ENDIF));
            add(b, I(.op = SGX535_FS_STORE, .src = {op2(b, SGX535_FS_ADD, i, one)}));
            add(b, I(.op = SGX535_FS_ENDLOOP));
            sum = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
        }
        outputs(b, sum, half, half, one);
        CHECK(run("coordinates in place", b->ir, b->n, &key, 16, seed));
        /* the reads' copies: none, but for values too far apart and a second read's */
        const unsigned most = (form & APART ? 2u : 0u) + (form & SHARED ? 2u : 0u) +
                              (form & SELECTED ? 2u : 0u); /* a compare's and its select's */
        unsigned copies = 0;
        for (uint32_t k = 0; !(form & ROUNDS) && k < body.instruction_count; k++) {
            char text[160];
            CHECK(sgx535_sim_text(body.words[2 * k], body.words[2 * k + 1], text, sizeof(text)));
            copies += !strncmp(text, "mov", 3);
        }
        CHECK(copies <= most);
    }

    /* one instruction for a repeated coordinate, five for a mirrored one, whose first takes no SA
     * operand */
    static const uint8_t modes[] = {SGX535_FS_WRAP_REPEAT, SGX535_FS_WRAP_MIRRORED};
    for (unsigned m = 0; m < 2; m++)
        for (unsigned from = 0; from < 3; from++) {
            key.sampler[3].wrap[0] = key.sampler[3].wrap[1] = modes[m];
            b->n = 0;
            const uint16_t x = add(b, from == 2 ? I(.op = SGX535_FS_UNIFORM)
                                                : I(.op = SGX535_FS_INPUT)),
                           y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
            texel_outputs(b, add(b, I(.op = SGX535_FS_TEX, .index = 3, .dim = 2, .src = {x, y},
                                      .mod = {from == 1 ? SGX535_USE_NEG : 0})));
            CHECK(run("wrapped in place", b->ir, b->n, &key, 64, seed));
            CHECK(body.instruction_count == (m ? 10u + (from == 2) : 2u) + 2u);
        }

    /* the temporary that the first coordinate keeps for the other one costs no program its place:
     * the most live values between the two */
    key = key4();
    for (unsigned live = SGX535_FS_TEMPS - 8u; live < SGX535_FS_TEMPS; live++) {
        uint16_t held[SGX535_FS_TEMPS], four[4];
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                       y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
        for (unsigned k = 0; k < live; k++)
            held[k] = add(b, I(.op = SGX535_FS_MAD, .src = {x, y, constf(b, (float)k / 64.0f)}));
        const uint16_t u = op2(b, SGX535_FS_ADD, x, held[0]);
        for (unsigned k = 0; k < 4; k++)
            four[k] = op2(b, SGX535_FS_MUL, y, held[k + 1u]);
        const uint16_t v = op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_ADD, four[0], four[1]),
                               op2(b, SGX535_FS_ADD, four[2], four[3]));
        uint16_t sum = x;
        for (unsigned k = 0; k < live; k++)
            sum = op2(b, SGX535_FS_ADD, sum, held[k]);
        const uint16_t tex = add(b, I(.op = SGX535_FS_TEX, .index = 3, .dim = 2, .src = {u, v}));
        outputs(b, sum, add(b, I(.op = SGX535_FS_TEXC, .src = {tex})), y, x);
        const enum sgx535_fs_status status = sgx535_fs_compile_registers(b->ir, b->n, &key, &body);
        CHECK(status == (live < SGX535_FS_TEMPS - 5u ? SGX535_FS_OK : SGX535_FS_ERR_LIMIT));
    }
    free(b);
}

/* The loads each wdf of BODY waits for (the fence's own wdf has none), as GROUPS; their number. */
static unsigned load_groups(unsigned groups[8])
{
    unsigned n = 0, loads = 0;
    for (uint32_t k = 0; k < body.instruction_count; k++) {
        char line[160];
        if (!sgx535_sim_text(body.words[2u * k], body.words[2u * k + 1u], line, sizeof(line)))
            return 99;
        if (strstr(line, "ldld"))
            loads++;
        else if (strstr(line, "wdf") && loads) {
            if (n < 8)
                groups[n] = loads;
            n++, loads = 0;
        }
    }
    return loads ? 99 : n; /* a load nothing waits for */
}
static unsigned constants_of(unsigned kind, uint32_t value)
{
    unsigned n = 0;
    for (uint32_t c = 1; c < body.constant_count; c++)
        n += body.constant[c].kind == kind && body.constant[c].value == value;
    return n;
}

/* A vec4 stored at the dword index 4 x (a varying's x) under mask 3 of the instance's area and
 * read back, each component a dword of its own: the color is the four loads. */
static void local_vec4(struct builder *b, uint32_t stride)
{
    uint16_t idx, v[4], l[4];
    b->n = 0;
    idx =
        add(b, I(.op = SGX535_FS_LOCAL_INDEX,
                 .src = {op2(b, SGX535_FS_MUL, add(b, I(.op = SGX535_FS_INPUT)), constf(b, 4.0f))},
                 .imm = 3u));
    for (unsigned c = 0; c < 4; c++)
        v[c] = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = (uint8_t)c));
    for (unsigned c = 0; c < 4; c++)
        add(b, I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, v[c]}, .imm = stride << 16 | 4u * c));
    for (unsigned c = 0; c < 4; c++)
        l[c] = add(b, I(.op = SGX535_FS_LOCAL_LOAD, .src = {idx}, .imm = stride << 16 | 4u * c));
    outputs(b, l[0], l[1], l[2], l[3]);
}

/* The area's layout: instance I of pipe P owns bytes (64 P + I) x stride from the area's
 * address, and an element is a dword of it. A vec4 per pixel from instances 0, 1, 32 and 63 on
 * both pipes lands where that says and nowhere else, and reads back (random inputs against the
 * interpreter, whose pixels each have an area of their own). */
static void local_memory_layout(unsigned *seed)
{
    static uint32_t image[LOCAL_WORDS];
    static const uint32_t instance[4] = {0, 1, 32, 63}, element[4] = {0, 3, 1, 2};
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    unsigned groups[8];
    uint32_t first, last, second;
    char want[32];
    CHECK(b != NULL);
    if (!b)
        return;
    local_vec4(b, LOCAL_STRIDE);
    CHECK(run("local vec4", b->ir, b->n, &key, 32, seed));
    /* the SA words: one for the area (not sa0), the mask, the offsets with the stride above */
    CHECK(constants_of(SGX535_FS_CONSTANT_LOCAL, LOCAL_STRIDE) == 1 &&
          body.constant[0].kind != SGX535_FS_CONSTANT_LOCAL &&
          constants_of(SGX535_FS_CONSTANT_LITERAL, 3u) == 1);
    for (unsigned c = 0; c < 4; c++)
        CHECK(constants_of(SGX535_FS_CONSTANT_LITERAL, LOCAL_STRIDE << 16 | 4u * c) == 1);
    /* the pipe base first: 64 strides x the pipe (g17 and 1) added to the area's word */
    snprintf(want, sizeof(want), "#0x%08x", 64u * LOCAL_STRIDE);
    CHECK(printed(&body, want, &first, NULL) >= 1 && first == 0 &&
          printed(&body, "g17", &first, NULL) == 1 && first == 1 &&
          printed(&body, "imae", &first, NULL) >= 1 && first == 2);
    /* four stores, the idf and its wdf, then four loads with one wdf */
    CHECK(printed(&body, "stld", &first, &last) == 4 && printed(&body, "idf", &second, NULL) == 1 &&
          last < second && printed(&body, "ldld", &first, &last) == 4 && second + 1u < first);
    CHECK(load_groups(groups) == 1 && groups[0] == 4 && printed(&body, "wdf", &first, &last) == 2 &&
          first == second + 1u && last > second);
    for (unsigned pipe = 0; pipe < 2; pipe++) {
        struct inputs in;
        struct sgx535_sim sim;
        memset(&in, 0, sizeof(in));
        in.height = 64.0f;
        if (!pipe)
            memset(image, 0, sizeof(image)), memset(local_mem, 0, sizeof(local_mem));
        for (unsigned p = 0; p < 4; p++)
            for (unsigned c = 0; c < 4; c++) {
                in.varying[p][0][0] = 0.25f * (float)element[p];
                in.varying[p][1][c] = (float)(1000u * pipe + 100u * p + 10u * c + 1u);
                image[((64u * pipe + instance[p]) * LOCAL_STRIDE / 4u) + element[p] + c] =
                    sgx535_sim_bits(in.varying[p][1][c]);
            }
        memcpy(local_instance, instance, sizeof(local_instance)), local_pipe = pipe;
        load(&sim, &key, &in);
        CHECK(sgx535_sim_run(&sim, variant.words, variant.instruction_count));
    }
    CHECK(!memcmp(local_mem, image, sizeof(image)));
    free(b);
}

/* Nine dwords stored and summed, with one more value alive (the 9 loads wait in groups of four,
 * and the last group before the first thing that is not a load). */
static void local_load_groups(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    unsigned groups[8];
    uint16_t idx, l[9], s[2];
    CHECK(b != NULL);
    if (!b)
        return;
    b->n = 0;
    idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX, .src = {constf(b, 0.0f)}, .imm = 1u));
    for (unsigned k = 0; k < 9; k++)
        add(b, I(.op = SGX535_FS_LOCAL_STORE,
                 .src = {idx, add(b, I(.op = SGX535_FS_INPUT, .index = (uint16_t)(k / 4u),
                                       .comp = (uint8_t)(k % 4u)))},
                 .imm = 64u << 16 | 4u * k));
    for (unsigned k = 0; k < 9; k++)
        l[k] = add(b, I(.op = SGX535_FS_LOCAL_LOAD, .src = {idx}, .imm = 64u << 16 | 4u * k));
    s[0] =
        op2(b, SGX535_FS_ADD, op2(b, SGX535_FS_ADD, l[0], l[1]), op2(b, SGX535_FS_ADD, l[2], l[3]));
    s[1] =
        op2(b, SGX535_FS_ADD, op2(b, SGX535_FS_ADD, l[4], l[5]), op2(b, SGX535_FS_ADD, l[6], l[7]));
    outputs(b, op2(b, SGX535_FS_MUL, s[0], constf(b, 0.25f)),
            op2(b, SGX535_FS_MUL, s[1], constf(b, 0.25f)), l[8], constf(b, 1.0f));
    CHECK(run("local nine loads", b->ir, b->n, &key, 32, seed));
    CHECK(load_groups(groups) == 3 && groups[0] == 4 && groups[1] == 4 && groups[2] == 1);
    free(b);
}

/* The stores of any path may be unfenced where two meet: a loop's back edge and its exit, and
 * the end of an IF whose branch fences for itself only. The model stops a load that follows
 * an unfenced store, so each runs on it and against the interpreter. */
static void local_flow(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    uint16_t idx, x, y, n, a;
    uint32_t first;
    CHECK(b != NULL);
    if (!b)
        return;
    /* a[0] += v, counted rounds (the load at the top reads the previous round's store) */
    b->n = 0;
    idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX, .src = {constf(b, 0.0f)}, .imm = 1u));
    y = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
    x = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1));
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {constf(b, 0.0f)}));
    add(b, I(.op = SGX535_FS_LOOP));
    n = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
    add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, n, y)}));
    add(b, I(.op = SGX535_FS_BREAK));
    add(b, I(.op = SGX535_FS_ENDIF));
    a = add(b, I(.op = SGX535_FS_LOCAL_LOAD, .src = {idx}, .imm = LOCAL_STRIDE << 16));
    add(b, I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, op2(b, SGX535_FS_ADD, a, x)},
             .imm = LOCAL_STRIDE << 16));
    add(b,
        I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_ADD, n, constf(b, 1.0f))}));
    add(b, I(.op = SGX535_FS_ENDLOOP));
    a = add(b, I(.op = SGX535_FS_LOCAL_LOAD, .src = {idx}, .imm = LOCAL_STRIDE << 16));
    outputs(b, op1(b, SGX535_FS_FRACT, a), x, constf(b, 0.0f), constf(b, 1.0f));
    CHECK(run("local loop", b->ir, b->n, &key, 64, seed));
    /* the load at the loop top fences, and the one after the loop */
    CHECK(printed(&body, "idf", &first, NULL) == 2);

    /* a store, then an IF whose branch loads (and so fences) and a load after it. The store's
     * index is a negated varying (the pack takes no modifier: it is moved first) and the loads'
     * the same negated by a multiply: they name one dword only if the first is right. */
    b->n = 0;
    y = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
    x = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1));
    idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX, .src = {x}, .mod = {SGX535_USE_NEG}, .imm = 1u));
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {constf(b, 0.0f)}));
    add(b, I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, x}, .imm = LOCAL_STRIDE << 16));
    idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX, .src = {op2(b, SGX535_FS_MUL, x, constf(b, -1.0f))},
                   .imm = 1u));
    add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, y, constf(b, 2.0f))}));
    a = add(b, I(.op = SGX535_FS_LOCAL_LOAD, .src = {idx}, .imm = LOCAL_STRIDE << 16));
    add(b,
        I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_MUL, a, constf(b, 0.5f))}));
    add(b, I(.op = SGX535_FS_ENDIF));
    a = add(b, I(.op = SGX535_FS_LOCAL_LOAD, .src = {idx}, .imm = LOCAL_STRIDE << 16));
    n = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
    outputs(b, a, n, constf(b, 0.0f), constf(b, 1.0f));
    CHECK(run("local if", b->ir, b->n, &key, 64, seed));
    CHECK(printed(&body, "idf", &first, NULL) == 2);

    /* stores nothing reads reach memory before the program ends */
    b->n = 0;
    idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX, .src = {constf(b, 0.0f)}, .imm = 1u));
    add(b,
        I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, constf(b, 1.0f)}, .imm = LOCAL_STRIDE << 16));
    outputs(b, constf(b, 0.5f), constf(b, 0.5f), constf(b, 0.5f), constf(b, 1.0f));
    CHECK(run("local store only", b->ir, b->n, &key, 4, seed));
    CHECK(printed(&body, "idf", &first, NULL) == 1 && printed(&body, "ldld", &first, NULL) == 0);
    free(b);
}

/* do { a[0] = x; x += 1; } while (...) with x from 1 and a[0] from 0: a cap of C leaves C in a[0].
 * The store of a handed-on value stands where a spill's would, but the round that the cap refuses
 * must not run it. */
static void local_store_at_cap(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    uint16_t idx, n, x, y, i, one;
    CHECK(b != NULL);
    if (!b)
        return;
    idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX, .src = {constf(b, 0.0f)}, .imm = 1u));
    n = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
    y = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1));
    one = constf(b, 1.0f);
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {constf(b, 0.0f)}));
    add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {one}));
    add(b,
        I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, constf(b, 0.0f)}, .imm = LOCAL_STRIDE << 16));
    add(b, I(.op = SGX535_FS_LOOP));
    i = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
    x = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
    add(b, I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, x}, .imm = LOCAL_STRIDE << 16));
    i = op2(b, SGX535_FS_ADD, i, one);
    x = op2(b, SGX535_FS_ADD, x, one);
    add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, i, n)}));
    add(b, I(.op = SGX535_FS_BREAK));
    add(b, I(.op = SGX535_FS_ENDIF));
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {i}));
    add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {x}));
    add(b, I(.op = SGX535_FS_ENDLOOP));
    x = add(b, I(.op = SGX535_FS_LOCAL_LOAD, .src = {idx}, .imm = LOCAL_STRIDE << 16));
    outputs(b, op2(b, SGX535_FS_MUL, x, constf(b, 0.125f)), y, constf(b, 0.0f), one);
    CHECK(run("local store at a loop's top", b->ir, b->n, &key, 16, seed));
    for (unsigned cap = 0; cap < 6; cap++) {
        struct inputs in;
        struct sgx535_sim sim;
        unsigned caps = 0;
        memset(&in, 0, sizeof(in));
        in.uniform[60] = sgx535_sim_bits(9.0f);
        for (unsigned p = 0; p < 4; p++)
            local_instance[p] = p;
        local_pipe = 0;
        memset(local_mem, 0, sizeof(local_mem));
        load(&sim, &key, &in);
        for (uint32_t c = 1; c < body.constant_count; c++)
            if (body.constant[c].kind == SGX535_FS_CONSTANT_LOOP_CAP)
                sim.sa[c] = sgx535_sim_bits((float)cap), caps++;
        CHECK(caps == 1 && sgx535_sim_run(&sim, variant.words, variant.instruction_count));
        for (unsigned p = 0; p < 4; p++)
            CHECK(f32(local_mem[p * LOCAL_STRIDE / 4u]) == (float)cap);
    }
    free(b);
}

/* The words of BODY's outermost loops: the instructions from each loop's first (the target of its
 * backward branch) to that branch, and among them the ones that wait for memory, which the loop cap
 * counts four times (fs_emit.c LOCAL_WEIGHT). */
static void loop_words(uint32_t *span, unsigned *waiting)
{
    uint32_t first[8], last[8], loops = 0;
    *span = 0, *waiting = 0;
    for (uint32_t k = 0; k < body.instruction_count; k++) {
        char line[160];
        unsigned back;
        if (sgx535_sim_text(body.words[2u * k], body.words[2u * k + 1u], line, sizeof(line)) &&
            sscanf(line, "br -#0x%x", &back) == 1 && loops < 8 && back <= k) {
            first[loops] = k - back, last[loops++] = k;
        }
    }
    for (uint32_t l = 0; l < loops; l++) {
        bool inner = false;
        for (uint32_t o = 0; o < loops; o++)
            inner |= o != l && first[o] <= first[l] && last[l] <= last[o];
        if (inner)
            continue;
        *span += last[l] - first[l] + 1u;
        for (uint32_t k = first[l]; k <= last[l]; k++) {
            char line[160];
            if (sgx535_sim_text(body.words[2u * k], body.words[2u * k + 1u], line, sizeof(line)) &&
                (strstr(line, "ldld") || strstr(line, "stld") || strstr(line, "idf") ||
                 strstr(line, "wdf")))
                ++*waiting;
        }
    }
}
/* One counted loop (rounds: uniform 60, its counter variable COUNTER; the caller ends it): a[0] += x
 * in its body when LOCAL, a counted loop of the same form inside it when NESTED. */
static void counted_loop(struct builder *b, uint16_t counter, uint16_t idx, uint16_t x, bool local,
                         bool nested)
{
    uint16_t n, a, y = add(b, I(.op = SGX535_FS_UNIFORM, .index = 60));
    add(b, I(.op = SGX535_FS_STORE, .index = counter, .src = {constf(b, 0.0f)}));
    add(b, I(.op = SGX535_FS_LOOP));
    n = add(b, I(.op = SGX535_FS_LOAD, .index = counter));
    add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, n, y)}));
    add(b, I(.op = SGX535_FS_BREAK));
    add(b, I(.op = SGX535_FS_ENDIF));
    if (nested) {
        counted_loop(b, (uint16_t)(counter + 1u), idx, x, local, false);
        add(b, I(.op = SGX535_FS_ENDLOOP));
    } else if (local) {
        a = add(b, I(.op = SGX535_FS_LOCAL_LOAD, .src = {idx}, .imm = LOCAL_STRIDE << 16));
        add(b, I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, op2(b, SGX535_FS_ADD, a, x)},
                 .imm = LOCAL_STRIDE << 16));
    }
    add(b, I(.op = SGX535_FS_STORE, .index = counter,
             .src = {op2(b, SGX535_FS_ADD, n, constf(b, 1.0f))}));
}
/* The loop cap's K: the instructions in loops, each ldld, stld, idf and wdf of them counted four
 * times and only inside loops (the fence after the last loop is not in it); a loop in a loop
 * once; and two loops one after the other, the first one's accesses not again in the second's. */
static void local_loop_cost(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned form = 0; form < 4; form++) {
        uint16_t idx, x, a, before;
        uint32_t span, cap = 0;
        unsigned waiting;
        b->n = 0;
        idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX, .src = {constf(b, 0.0f)}, .imm = 1u));
        x = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1));
        /* a store and a load before the loops: a fence, a load, a wait that no loop counts */
        add(b, I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, x}, .imm = LOCAL_STRIDE << 16 | 4u));
        before =
            add(b, I(.op = SGX535_FS_LOCAL_LOAD, .src = {idx}, .imm = LOCAL_STRIDE << 16 | 4u));
        counted_loop(b, 0, idx, x, form != 2, form == 1);
        add(b, I(.op = SGX535_FS_ENDLOOP));
        if (form == 3) { /* then a loop without accesses */
            counted_loop(b, 2, idx, x, false, false);
            add(b, I(.op = SGX535_FS_ENDLOOP));
        }
        a = add(b, I(.op = SGX535_FS_LOCAL_LOAD, .src = {idx}, .imm = LOCAL_STRIDE << 16));
        outputs(b, op1(b, SGX535_FS_FRACT, a), x, before, constf(b, 1.0f));
        CHECK(run("local loop cost", b->ir, b->n, &key, 8, seed));
        loop_words(&span, &waiting);
        for (uint32_t c = 1; c < body.constant_count; c++)
            if (body.constant[c].kind == SGX535_FS_CONSTANT_LOOP_CAP)
                cap = body.constant[c].value;
        CHECK(span > 8u && cap == span + 3u * waiting);
        CHECK((form == 2) == (waiting == 0) && (form == 2 || waiting >= 4));
    }
    free(b);
}

/* The reads inside a program's loops, uniform or per-pixel, which their price counts, stand above
 * its loop instructions; one outside does not count. */
static void loop_reads(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned form = 0; form < 6; form++) {
        const unsigned reads = form % 3u, varying = form / 3u;
        b->n = 0;
        key.level0 = (uint16_t)varying; /* of the read before the loop */
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)), one = constf(b, 1.0f),
                       before = add(b, I(.op = SGX535_FS_TEX, .dim = 2,
                                         .comp = SGX535_FS_TEX_IMPLICIT, .src = {x, x}));
        add(b, I(.op = SGX535_FS_STORE, .src = {constf(b, 0.0f)}));
        add(b, I(.op = SGX535_FS_LOOP, .imm = varying));
        uint16_t sum = add(b, I(.op = SGX535_FS_LOAD));
        const uint16_t end = varying ? x : add(b, I(.op = SGX535_FS_UNIFORM));
        add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, sum, end)}));
        add(b, I(.op = SGX535_FS_BREAK));
        add(b, I(.op = SGX535_FS_ENDIF));
        for (unsigned r = 0; r < reads; r++) {
            const uint16_t t = add(b, I(.op = SGX535_FS_TEX, .index = (uint16_t)(r + 1u), .dim = 2,
                                        .comp = SGX535_FS_TEX_LOD, .src = {sum, x, one}));
            sum = op2(b, SGX535_FS_ADD, sum, add(b, I(.op = SGX535_FS_TEXC, .src = {t})));
        }
        add(b, I(.op = SGX535_FS_STORE, .src = {op2(b, SGX535_FS_ADD, sum, one)}));
        add(b, I(.op = SGX535_FS_ENDLOOP));
        sum = add(b, I(.op = SGX535_FS_LOAD));
        outputs(b, sum, sum, add(b, I(.op = SGX535_FS_TEXC, .src = {before})), one);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        CHECK(body.per_instance == varying);
        unsigned caps = 0;
        for (uint32_t c = 1; c < body.constant_count; c++)
            if (body.constant[c].kind == SGX535_FS_CONSTANT_LOOP_CAP) {
                caps++;
                CHECK(body.constant[c].value >> 16 == reads &&
                      (body.constant[c].value & 0xffffu) > 3u + reads &&
                      (body.constant[c].value & 0xffffu) < body.instruction_count);
            }
        CHECK(caps == 1);
    }
    free(b);
}

/* The price of a loop of OUTER rounds, 0: not known, round one of INNER, with FETCHES in the inner
 * one and FETCHES behind both. */
static uint32_t loop_price(struct builder *b, uint16_t outer, uint16_t inner, unsigned fetches)
{
    const struct sgx535_fs_key key = key4();
    b->n = 0;
    const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)), one = constf(b, 1.0f);
    add(b, I(.op = SGX535_FS_STORE, .src = {constf(b, 0.0f)}));
    for (unsigned depth = 0; depth < 2; depth++) {
        add(b, I(.op = SGX535_FS_LOOP, .index = depth ? inner : outer));
        add(b, I(.op = SGX535_FS_IF,
                 .src = {op2(b, SGX535_FS_SGE, add(b, I(.op = SGX535_FS_LOAD)), x)}));
        add(b, I(.op = SGX535_FS_BREAK));
        add(b, I(.op = SGX535_FS_ENDIF));
    }
    uint16_t sum = x;
    for (unsigned place = 0; place < 2; place++) {
        for (unsigned f = 0; f < fetches; f++) {
            const uint16_t t = add(b, I(.op = SGX535_FS_FETCH, .imm = 1, .src = {place ? sum : x}));
            sum = op2(b, SGX535_FS_ADD, sum, add(b, I(.op = SGX535_FS_FETCHC, .src = {t})));
        }
        if (place)
            break;
        add(b, I(.op = SGX535_FS_STORE,
                 .src = {op2(b, SGX535_FS_ADD, add(b, I(.op = SGX535_FS_LOAD)), sum)}));
        add(b, I(.op = SGX535_FS_ENDLOOP));
        add(b, I(.op = SGX535_FS_ENDLOOP));
        sum = add(b, I(.op = SGX535_FS_LOAD));
    }
    outputs(b, sum, sum, sum, one);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    return body.price;
}

/* A program's price: each loop's rounds up to its own bound, those of a nested one for each round
 * round it, 16 where no bound is known, and four for an instruction that waits for memory. */
static void loop_prices(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned fetches = 0; fetches < 2; fetches++) {
        const uint32_t once = loop_price(b, 1, 1, fetches);
        CHECK(once == body.instruction_count + 2u * fetches * 6u);
        const uint32_t inner = loop_price(b, 1, 2, fetches) - once,
                       outer = loop_price(b, 2, 1, fetches) - once;
        CHECK(inner > 6u + 6u * fetches && outer > inner && once > outer);
        CHECK(loop_price(b, 5, 24, fetches) == once + 4u * outer + 5u * 23u * inner);
        CHECK(loop_price(b, 0, 3, fetches) == loop_price(b, 16, 3, fetches));
        CHECK(loop_price(b, 3, 0, fetches) == loop_price(b, 3, 16, fetches));
        CHECK(loop_price(b, UINT16_MAX, UINT16_MAX, fetches) == UINT32_MAX);
    }
    free(b);
}

/* What a draw's loops may run and what they are charged (sgx535_loop_draw). */
static void loop_draws(void)
{
    struct sgx535_loop_trips t = {.count = 1, .known = true, .loop[0] = {.top = 1, .step = 1.0f}};
    const uint64_t screen = 1024u * 768u, band = 2u * 1024u, price = sgx535_loop_pixel_price(20, 1);
    const uint32_t cap = sgx535_loop_cap(screen, 20u);
    const uint64_t jobs = sgx535_loop_room(0);
    struct sgx535_loop_draw l;
    CHECK(price == 200u && sgx535_loop_vertex_price(84u) == 546u && cap == 22u);
    /* a job is 1.0 s of code at SGX535_LOOP_RATE, or 0.5 s of loops */
    CHECK(SGX535_LOOP_JOB == SGX535_LOOP_RATE);
    for (uint32_t rounds = 0; rounds < 80u; rounds++) {
        t.loop[0].limit = (float)rounds;
        l = sgx535_loop_draw(&t, NULL, 0, screen, band, 32u, price, cap, jobs, false);
        /* 60 tops of the whole target are twenty jobs */
        const bool whole = rounds + 1u <= 60u;
        CHECK(l.price == price && l.cut == !whole);
        /* past them it runs the rounds that they hold */
        CHECK(l.cap == (!whole ? 59u : rounds < cap ? cap : rounds + 1u));
        CHECK(l.passes == (whole ? rounds + 1u : 60u));
        CHECK(sgx535_loop_charge(&l, screen) == l.passes * price * screen &&
              sgx535_loop_charge(&l, screen) <= (uint64_t)SGX535_LOOP_JOBS * SGX535_LOOP_JOB);
    }
    /* beside vertex loops of V jobs those of the fragment program get 5 / V, twenty at most */
    CHECK(jobs == 20u * (uint64_t)SGX535_LOOP_JOB &&
          sgx535_loop_room(SGX535_LOOP_JOB / 4u) == jobs &&
          sgx535_loop_room(SGX535_LOOP_JOB) == jobs / 4u &&
          sgx535_loop_room(5u * (uint64_t)SGX535_LOOP_JOB) == SGX535_LOOP_JOB &&
          !sgx535_loop_room(UINT64_MAX));
    /* fewer jobs hold less, but never less than an unknown bound gets */
    l = sgx535_loop_draw(&t, NULL, 0, screen, band, 32u, price, cap, jobs / 2u, false);
    CHECK(l.cap == 29u && l.cut);
    l = sgx535_loop_draw(&t, NULL, 0, screen, band, 32u, price, cap, 0, false);
    CHECK(l.cap == cap && l.cut);
    /* few pixels are charged as 32 */
    CHECK(sgx535_loop_charge(&l, 1u) == sgx535_loop_charge(&l, 32u) &&
          sgx535_loop_charge(&l, 33u) > sgx535_loop_charge(&l, 32u));
    /* an unknown bound keeps its cap, and is charged for it */
    t.known = false;
    l = sgx535_loop_draw(&t, NULL, 0, screen, band, 32u, price, cap, jobs, false);
    CHECK(l.cap == cap && l.passes == cap + 1u && !l.cut);
    /* a round so long that the narrowest band holds only four of them: known loops within
     * them run whole, and longer or unknown ones end there, below their cap */
    const uint64_t dear = 5u * sgx535_loop_pixel_price(10000u, 16u) / 2u;
    CHECK(sgx535_loop_cap(4096u, 10000u) == 8u && 4u * dear * 4096u <= SGX535_LOOP_LEAST &&
          5u * dear * 4096u > SGX535_LOOP_LEAST);
    for (uint32_t rounds = 1; rounds < 10u; rounds++) {
        t.known = rounds < 9u, t.loop[0].limit = (float)rounds;
        l = sgx535_loop_draw(&t, NULL, 0, 4096u, 4096u, 32u, dear, 8u, jobs, false);
        CHECK(l.cap == 3u && l.cut == (t.known && rounds > 2u) &&
              sgx535_loop_charge(&l, 4096u) <= SGX535_LOOP_LEAST);
    }
    /* few instances of a long body get the rounds that end the smallest draws */
    l = sgx535_loop_draw(&t, NULL, 0, 16u, 4u, 32u, sgx535_loop_pixel_price(203u, 0),
                         sgx535_loop_cap(16u, 203u), jobs, false);
    CHECK(l.cap == SGX535_LOOP_ROUNDS_MAX);
    l = sgx535_loop_draw(&t, NULL, 0, 16u, 0, 16u, sgx535_loop_vertex_price(170u),
                         sgx535_loop_cap(16u, 170u), jobs, false);
    CHECK(l.cap == SGX535_LOOP_ROUNDS_MAX);
    /* and half of them each where both programs have loops, whose smallest parts share a job */
    for (unsigned both = 0; both < 2u; both++) {
        l = sgx535_loop_draw(&t, NULL, 0, 16u, 0, 16u, sgx535_loop_vertex_price(1000u),
                             SGX535_LOOP_ROUNDS_MAX, jobs, both);
        const uint64_t most = SGX535_LOOP_LEAST / (1u + both);
        CHECK(sgx535_loop_charge(&l, 1u) <= most &&
              sgx535_loop_charge(&l, 1u) > most - 16u * l.price);
    }
    /* the count is that of the F32 counter; one that leaves the exact integers is endless */
    static const float limits[] = {1000.0f, 8388000.0f, 8388608.0f, 8389000.0f, 30000000.0f};
    for (uint32_t k = 0; k < sizeof(limits) / sizeof(limits[0]); k++)
        for (int sign = 1; sign >= -1; sign -= 2) {
            uint64_t tops = 1;
            for (float i = 0.0f; i < limits[k]; i += 333.0f)
                tops++;
            t = (struct sgx535_loop_trips){
                .count = 1,
                .known = true,
                .loop[0] = {.top = 1,
                            .compare = sign > 0 ? SGX535_LOOP_GE : SGX535_LOOP_LE,
                            .step = (float)sign * 333.0f,
                            .limit = (float)sign * limits[k]}};
            const uint64_t counted = sgx535_loop_tops(&t, NULL, 0);
            CHECK(counted == (limits[k] > 8388500.0f ? SGX535_LOOP_ENDLESS : tops));
        }
    /* a limit beside 0 or a round's value, whose distance to the start F64 rounds */
    static const struct {
        uint8_t compare;
        float init, step, limit;
        uint64_t tops;
    } near[] = {{SGX535_LOOP_GE, -5.0f, 5.0f, 1e-20f, 3},
                {SGX535_LOOP_LE, 8.0f, -1.0f, -1e-20f, 10},
                {SGX535_LOOP_GT, -5.0f, 5.0f, -1e-20f, 2},
                {SGX535_LOOP_LT, 8.0f, -1.0f, 1e-20f, 9},
                {SGX535_LOOP_GT, 0.0f, 1.0f, 4.0f, 6},
                {SGX535_LOOP_GE, 0.0f, 1.0f, 4.0f, 5},
                {SGX535_LOOP_GE, 0.0f, 0.0f, 4.0f, SGX535_LOOP_ENDLESS},
                {SGX535_LOOP_GE, -9000000.0f, 1000.0f, 0.0f, SGX535_LOOP_ENDLESS}};
    for (uint32_t k = 0; k < sizeof(near) / sizeof(near[0]); k++) {
        t = (struct sgx535_loop_trips){.count = 1,
                                       .known = true,
                                       .loop[0] = {.top = 1,
                                                   .compare = near[k].compare,
                                                   .init = near[k].init,
                                                   .step = near[k].step,
                                                   .limit = near[k].limit}};
        CHECK(sgx535_loop_tops(&t, NULL, 0) == near[k].tops);
    }
    /* a nest whose product passes 64 bits, 2^24 rounds of 2^40 - 1 tops, is endless */
    t = (struct sgx535_loop_trips){
        .count = 3,
        .known = true,
        .loop = {{.inner = 1, .top = 1, .init = -8388608.0f, .step = 1.0f, .limit = 8388607.5f},
                 {.inner = 1, .step = 1.0f, .limit = 1048574.0f},
                 {.top = 1, .step = 1.0f, .limit = 1048575.0f}}};
    CHECK(sgx535_loop_tops(&t, NULL, 0) == SGX535_LOOP_ENDLESS);
    /* and one just below SGX535_LOOP_ENDLESS is counted: 2^20 - 1 rounds of 2^20 tops, and 2^20 */
    t = (struct sgx535_loop_trips){
        .count = 2,
        .known = true,
        .loop = {{.inner = 1, .top = 1, .step = 1.0f, .limit = 1048575.0f},
                 {.top = 1, .step = 1.0f, .limit = 1048574.0f}}};
    CHECK(sgx535_loop_tops(&t, NULL, 0) == UINT64_C(1048575) * 1048575u + 1048576u);
    /* An unknown bound beside straight code: a draw past a band's code has the budget in each band,
     * so its cap is a band's, of whole pairs of rows; a round past it leaves a pair of rows. */
    CHECK(sgx535_loop_pixel_cap(1366u * 768u, 2732u, 300u, 50u) == 28u &&
          sgx535_loop_pixel_cap(1366u * 768u, 2732u, 300u, 150u) == 12u &&
          sgx535_loop_pixel_cap(1366u * 768u, 2732u, 0, 583u) == 4u &&
          sgx535_loop_pixel_cap(1366u * 768u, 2732u, 0, 100000u) ==
              sgx535_loop_cap(2732u, 100000u) &&
          sgx535_loop_pixel_cap(4096u, 128u, 300u, 50u) == sgx535_loop_cap(4096u, 50u) &&
          sgx535_loop_pixel_cap(0, 0, 300u, 50u) == sgx535_loop_cap(0, 50u));
    /* one that not even a job holds runs none */
    l = sgx535_loop_draw(&t, NULL, 0, 4096u, 4096u, 32u, SGX535_LOOP_LEAST, 8u, jobs, false);
    CHECK(l.cap == 0u);
}

/* A sample in flight shares the loads' data return (DRC0): the load waits for it first, and the
 * fence of a store before it too (idf waits on the same return). */
static void local_after_sample(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned store = 0; store < 2u; store++) {
        uint16_t x, y, v, t, idx, l;
        uint32_t sample, wait_at, fence_at, load_at;
        b->n = 0;
        x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
        y = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1));
        v = op2(b, SGX535_FS_MUL, x, y);
        t = add(b, I(.op = SGX535_FS_TEX, .index = 2, .dim = 2, .comp = SGX535_FS_TEX_LOD,
                     .src = {v, y, constf(b, 1.0f)}));
        idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX, .src = {constf(b, 0.0f)}, .imm = 1u));
        if (store)
            add(b, I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, x}, .imm = LOCAL_STRIDE << 16));
        l = add(b, I(.op = SGX535_FS_LOCAL_LOAD, .src = {idx}, .imm = LOCAL_STRIDE << 16));
        outputs(b, add(b, I(.op = SGX535_FS_TEXC, .comp = 1, .src = {t})), l, x, constf(b, 1.0f));
        CHECK(run("local after sample", b->ir, b->n, &key, 16, seed));
        CHECK(printed(&body, "smp", &sample, NULL) == 1 &&
              printed(&body, "ldld", &load_at, NULL) == 1);
        CHECK(printed(&body, "wdf", &wait_at, NULL) >= 1 && sample < wait_at && wait_at < load_at);
        if (store)
            CHECK(printed(&body, "idf", &fence_at, NULL) == 1 && wait_at < fence_at);
    }
    free(b);
}

/* A load nothing reads is no access: the program is the one without it. */
static void local_unread(void)
{
    static struct sgx535_fs_program plain;
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    uint16_t idx;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned dead = 0; dead < 2u; dead++) {
        struct sgx535_fs_program *p = dead ? &body : &plain;
        uint16_t x;
        b->n = 0;
        x = add(b, I(.op = SGX535_FS_INPUT));
        idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX, .src = {x}, .imm = 7u));
        add(b, I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, x}, .imm = LOCAL_STRIDE << 16));
        if (dead)
            add(b, I(.op = SGX535_FS_LOCAL_LOAD, .src = {idx}, .imm = LOCAL_STRIDE << 16 | 4u));
        outputs(b, x, x, x, x);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, p) == SGX535_FS_OK);
        if (dead) {
            CHECK(p->instruction_count == plain.instruction_count && p->temps == plain.temps &&
                  p->constant_count == plain.constant_count);
            CHECK(!memcmp(p->words, plain.words, 8u * plain.instruction_count));
        }
    }
    /* with no store, no area either: no pipe base, no SA word for it */
    b->n = 0;
    idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX, .src = {constf(b, 0.0f)}, .imm = 1u));
    add(b, I(.op = SGX535_FS_LOCAL_LOAD, .src = {idx}, .imm = LOCAL_STRIDE << 16));
    outputs(b, constf(b, 0.5f), constf(b, 0.5f), constf(b, 0.5f), constf(b, 1.0f));
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    CHECK(printed(&body, "g17", NULL, NULL) == 0 &&
          constants_of(SGX535_FS_CONSTANT_LOCAL, LOCAL_STRIDE) == 0);
    free(b);
}

/* Quad programs: each pixel, an invalid one too, keeps three values in its own area and loads one
 * by an index of its own, for a gradient, for the coordinates of an implicit read, or for the level
 * of a read whose texture words USE chooses. Until the last of these no access skips the invalid
 * pixels, nor does what makes its address. */
static void local_quads(unsigned *seed)
{
    enum { GRADIENT, IMPLICIT, LEVEL };
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned form = GRADIENT; form <= LEVEL; form++) {
        struct sgx535_fs_key key = key4();
        uint16_t v[3], x, y, idx, got;
        uint32_t last = 0, first = 0;
        b->n = 0;
        x = add(b, I(.op = SGX535_FS_INPUT)), y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
        for (unsigned k = 0; k < 3; k++) {
            v[k] = op2(b, SGX535_FS_ADD, x, constf(b, (float)k * 0.25f));
            idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX, .src = {constf(b, (float)k)}, .imm = 3u));
            add(b, I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, v[k]}, .imm = LOCAL_STRIDE << 16));
        }
        idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX,
                       .src = {op2(b, SGX535_FS_SLT, y, constf(b, 0.0f))}, .imm = 3u));
        got = add(b, I(.op = SGX535_FS_LOCAL_LOAD, .src = {idx}, .imm = LOCAL_STRIDE << 16 | 4u));
        if (form == GRADIENT)
            x = op2(b, SGX535_FS_ADD, op1(b, SGX535_FS_DDX, got), op1(b, SGX535_FS_DDY, got));
        else {
            if (form == LEVEL)
                key.sampler[2] = (struct sgx535_fs_sampler){
                    .linear = 1, .stride_mip_linear = 1, .stride_levels = 3};
            x = add(b, I(.op = SGX535_FS_TEX, .index = 2, .dim = 2,
                         .comp = form == LEVEL ? SGX535_FS_TEX_LOD : SGX535_FS_TEX_IMPLICIT,
                         .src = {got, y, got}));
            x = add(b, I(.op = SGX535_FS_TEXC, .src = {x}));
        }
        outputs(b, x, x, got, x);
        CHECK(form == LEVEL ? sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK
                            : run("local memory in a quad program", b->ir, b->n, &key, 32, seed));
        CHECK(body.uses_derivatives && printed(&body, "stld [", NULL, NULL) == 3u &&
              printed(&body, "ldld.bpcache", &first, NULL) == 1u);
        /* the load, its address and base stand before the last read or gradient */
        CHECK(!printed(&body, form == GRADIENT ? "fdsy" : "smp", NULL, &last) || first < last);
        for (uint32_t k = 0; k < last; k++)
            CHECK(!(body.words[2u * k + 1u] >> 23 & 1u));
    }
    free(b);
}

/* What the backend refuses: a stride past the pipe prologue's limit, per-pixel flow, and the IR
 * that is not one of the three ops' shapes. */
static void local_refusals(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    uint16_t x, idx, store;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned k = 0; k < 8u; k++) {
        const uint32_t stride[8] = {SGX535_USE_LOCAL_MAX_STRIDE,
                                    SGX535_USE_LOCAL_MAX_STRIDE + 4u,
                                    0,
                                    6,
                                    LOCAL_STRIDE,
                                    LOCAL_STRIDE,
                                    LOCAL_STRIDE,
                                    LOCAL_STRIDE};
        const enum sgx535_fs_status want[8] = {SGX535_FS_OK,           SGX535_FS_ERR_LIMIT,
                                               SGX535_FS_ERR_ARGUMENT, SGX535_FS_ERR_ARGUMENT,
                                               SGX535_FS_ERR_ARGUMENT, SGX535_FS_ERR_ARGUMENT,
                                               SGX535_FS_ERR_ARGUMENT, SGX535_FS_ERR_ARGUMENT};
        if (k >= 2 && !POULSBACK_SELFCHECK)
            continue;
        b->n = 0;
        x = add(b, I(.op = SGX535_FS_INPUT));
        idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX, .src = {x}, .imm = 7u));
        store = add(b, I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, x},
                         .imm = stride[k] << 16 | (k == 4 ? 2u : 0u)));
        /* 5: a second access with another stride; 6: the index used as a value; 7: a store */
        if (k == 5)
            add(b, I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, x}, .imm = 64u << 16));
        if (k >= 6)
            x = op2(b, SGX535_FS_ADD, k == 6 ? idx : store, x);
        outputs(b, x, x, x, x);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == want[k]);
        if (k == 1)
            CHECK(body.reason && !strcmp(body.reason, "local stride"));
    }
    /* more code than a program holds (three instructions a store): refused, not overrun */
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT));
    idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX, .src = {x}, .imm = 7u));
    for (unsigned k = 0; k < 700u; k++)
        add(b, I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, x}, .imm = LOCAL_STRIDE << 16));
    outputs(b, x, x, x, x);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_LIMIT && body.reason &&
          !strcmp(body.reason, "code size"));
    /* per-pixel flow (a marked loop) allows no ops past TEXSIZE, so none of the three */
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT));
    idx = add(b, I(.op = SGX535_FS_LOCAL_INDEX, .src = {x}, .imm = 7u));
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {constf(b, 0.0f)}));
    add(b, I(.op = SGX535_FS_LOOP, .imm = 1));
    add(b, I(.op = SGX535_FS_IF,
             .src = {op2(b, SGX535_FS_SGE, add(b, I(.op = SGX535_FS_LOAD, .index = 0)), x)}));
    add(b, I(.op = SGX535_FS_BREAK));
    add(b, I(.op = SGX535_FS_ENDIF));
    add(b, I(.op = SGX535_FS_LOCAL_STORE, .src = {idx, x}, .imm = LOCAL_STRIDE << 16));
    add(b, I(.op = SGX535_FS_STORE, .index = 0,
             .src = {op2(b, SGX535_FS_ADD, add(b, I(.op = SGX535_FS_LOAD, .index = 0)),
                         constf(b, 1.0f))}));
    add(b, I(.op = SGX535_FS_ENDLOOP));
    outputs(b, x, x, x, x);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED);
    free(b);
}

/* An sRGB unit decoded in USE: a dependent read through a descriptor without GAMMA,
 * nearest and bilinear, against IEC 61966-2-1 with decode before interpolation. */
static uint32_t srgb_texel(void *data, unsigned sampler, unsigned plane, const float c[3],
                           unsigned dim)
{
    /* two by one: bytes 16, 128, 255 and alpha 64; 200, 4, 96 and alpha 128 */
    (void)data, (void)sampler, (void)plane, (void)dim;
    return c[0] < 0.5f ? UINT32_C(0x401080ff) : UINT32_C(0x80c80460);
}
/* DATA: the byte of every channel. */
static uint32_t srgb_grey(void *data, unsigned sampler, unsigned plane, const float c[3],
                          unsigned dim)
{
    (void)sampler, (void)plane, (void)c, (void)dim;
    return UINT32_C(0x01010101) * *(const unsigned *)data;
}
static void srgb_in_use(void)
{
    static struct sgx535_sim sim, start;
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {0};
    uint32_t code[2u * (SGX535_FS_MAX_WORDS / 2u + 1u)];
    uint16_t x, y, tex;
    static const unsigned texels[2][4] = {{16, 128, 255, 64}, {200, 4, 96, 128}};
    CHECK(b != NULL);
    if (!b)
        return;
    key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
    key.sampler[0].result = SGX535_FS_RESULT_U16X4;
    key.sampler[0].storage = SGX535_FS_RESULT_U8X4;
    key.sampler[0].decode = SGX535_FS_DECODE_DEPENDENT;
    x = add(b, I(.op = SGX535_FS_INPUT));
    y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
    tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {op2(b, SGX535_FS_MUL, x, y), y}));
    texel_outputs(b, tex);
    for (unsigned filtered = 0; filtered < 2; filtered++) {
        unsigned sa = 0;
        key.sampler[0].decode_linear = (uint8_t)filtered;
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        memcpy(code, body.words, 8u * body.instruction_count);
        code[2u * body.instruction_count] = 0;
        code[2u * body.instruction_count + 1u] = 0xf8040140u;
        memset(&sim, 0, sizeof(sim));
        sim.sample = srgb_texel;
        for (uint32_t c = 1; c < body.constant_count; c++) {
            const struct sgx535_fs_constant *k = &body.constant[c];
            CHECK(k->kind != SGX535_FS_CONSTANT_TEXTURE);
            sim.sa[c] = k->kind == SGX535_FS_CONSTANT_TEXTURE_DECODE
                            ? 0x7e000000u | k->value >> 2 << 2
                        : k->kind == SGX535_FS_CONSTANT_TEXSIZE
                            ? sgx535_sim_bits(k->value & 3u ? 1.0f : 2.0f)
                            : k->value;
            sa += k->kind == SGX535_FS_CONSTANT_TEXTURE_DECODE;
        }
        CHECK(sa == 3);
        for (unsigned p = 0; p < 4; p++) {
            sim.pixel[p].pa[body.iteration[0].pa] = sgx535_sim_bits(p & 1u ? 0.75f : 0.25f);
            sim.pixel[p].pa[body.iteration[0].pa + 1u] = sgx535_sim_bits(1.0f);
        }
        if (filtered)
            sim.pixel[3].pa[body.iteration[0].pa] = sgx535_sim_bits(0.5f);
        start = sim;
        CHECK(sgx535_sim_run(&sim, code, body.instruction_count + 1u));
        for (unsigned p = 0; p < 4; p++)
            for (unsigned c = 0; c < 4; c++) {
                const float got = sgx535_sim_f32(sim.pixel[p].r[body.color[c].number]);
                const unsigned at = p & 1u ? 1u : 0u;
                const float one =
                    c < 3 ? srgb_linear(texels[at][c]) : (float)texels[at][c] / 255.0f;
                const float mid = c < 3
                                      ? (srgb_linear(texels[0][c]) + srgb_linear(texels[1][c])) / 2
                                      : (float)(texels[0][c] + texels[1][c]) / 510.0f;
                /* U = 0.5 across a two-texel row lies halfway between the texels */
                const float want = filtered && p == 3 ? mid : one;
                CHECK(fabsf(got - want) < 1.0f / 1024.0f);
            }
        /* Every byte lands on the curve: the limit has room for F32's rounding of the power's base,
         * of its logarithm and of the product with 2.4, for nothing else. */
        float furthest = 0.0f;
        start.sample = srgb_grey;
        for (unsigned byte = 0; byte < 256; byte++) {
            sim = start;
            sim.sample_data = &byte;
            CHECK(sgx535_sim_run(&sim, code, body.instruction_count + 1u));
            for (unsigned c = 0; c < 3; c++)
                furthest =
                    fmaxf(furthest, fabsf(sgx535_sim_f32(sim.pixel[0].r[body.color[c].number]) -
                                          srgb_linear(byte)));
        }
        CHECK(furthest <= 0x1p-21f);
    }
    /* A direct read keeps the texture unit's GAMMA until the form says otherwise. */
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT));
    y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
    tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {x, y}));
    x = add(b, I(.op = SGX535_FS_TEXC, .src = {tex}));
    outputs(b, x, x, x, x);
    key.sampler[0].decode_linear = 0;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    unsigned direct = 0;
    for (uint32_t i = 0; i < body.iteration_count; i++)
        direct += body.iteration[i].texture && body.iteration[i].dwords == 2;
    CHECK(direct == 1);
    key.sampler[0].decode = SGX535_FS_DECODE_ALWAYS;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    direct = 0;
    for (uint32_t i = 0; i < body.iteration_count; i++)
        direct += body.iteration[i].texture;
    CHECK(!direct && body.constant[1].kind == SGX535_FS_CONSTANT_TEXTURE_DECODE);
    free(b);
}

/* stride_levels: each level's words name it, each level one colour. */
static const unsigned chain_texel[4] = {40, 200, 90, 77};
static uint32_t chain_read(void *data, unsigned sampler, unsigned plane, const float c[3],
                           unsigned dim)
{
    const unsigned t[4] = {chain_texel[0] + sampler * 16u, chain_texel[1] - sampler * 8u,
                           chain_texel[2], chain_texel[3]};
    (void)data, (void)plane, (void)c, (void)dim;
    return (uint32_t)t[3] << 24 | (uint32_t)t[0] << 16 | (uint32_t)t[1] << 8 | t[2];
}
/* Channel C of the colour a body leaves in temporaries: a float, or a byte of a texel moved whole. */
static float body_channel(const struct sgx535_fs_program *p, const struct sgx535_sim_pixel *pixel,
                          unsigned c)
{
    static const uint8_t byte[4] = {2, 1, 0, 3};
    if (p->color_form == SGX535_FS_COLOR_FLOAT)
        return sgx535_sim_f32(pixel->r[p->color[c].number]);
    CHECK(p->color_form == SGX535_FS_COLOR_WORD && p->color_word.opcode == SGX535_USE_MOV &&
          p->color_word.src[1].bank == SGX535_USE_R);
    return (float)(pixel->r[p->color_word.src[1].number] >> 8u * byte[c] & 255u) / 255.0f;
}
static void chain_quad(const struct sgx535_fs_program *p, const uint32_t *code, float step,
                       unsigned level, bool srgb, bool wrapped)
{
    static struct sgx535_sim sim;
    const float w = 257.0f, h = 277.0f;
    memset(&sim, 0, sizeof(sim));
    sim.sample = chain_read;
    for (uint32_t c = 1; c < p->constant_count; c++) {
        const struct sgx535_fs_constant *k = &p->constant[c];
        sim.sa[c] = k->kind == SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL
                        ? 0x7e000000u | (k->value >> 4 & 15u) << 4
                    : k->kind == SGX535_FS_CONSTANT_TEXSIZE ? sgx535_sim_bits(k->value & 3u ? h : w)
                                                            : k->value;
    }
    for (unsigned q = 0; q < 4; q++) {
        /* steps of STEP texels in x and y, past 1 where the read wraps */
        const float u = (wrapped ? 1.25f : 0.25f) + (float)(q & 1u) * step / w,
                    v = 0.25f + (float)(q >> 1) * step / h;
        sim.pixel[q].pa[p->iteration[0].pa] = sgx535_sim_bits(u);
        sim.pixel[q].pa[p->iteration[0].pa + 1u] = sgx535_sim_bits(v);
    }
    CHECK(sgx535_sim_run(&sim, code, p->instruction_count + 1u));
    for (unsigned q = 0; q < 4; q++)
        for (unsigned c = 0; c < 4; c++) {
            const unsigned texel = c == 0   ? chain_texel[0] + level * 16u
                                   : c == 1 ? chain_texel[1] - level * 8u
                                            : chain_texel[c];
            const float want = srgb && c < 3 ? srgb_linear(texel) : (float)texel / 255.0f;
            CHECK(fabsf(body_channel(p, &sim.pixel[q], c) - want) < 1.0f / 512.0f);
        }
}
/* A container read (SGX535_FS_APRON_CONTAINER). USE gives the unit each coordinate
 * wrapped where it wraps it (REPEAT, MIRRORED) and scaled by N/P plus the map's bias, and GL's
 * lambda at N from the unwrapped coordinates, the bias and the LOD clamps applied, as an explicit
 * LOD; under container_unit_lod on two axes the unit wraps, the scaled coordinates and GL's
 * combined bias (none for an implicit read without one) for the unit's own LOD (whose rho at P is
 * GL's at N). */
static struct {
    float coord[4][2], lod[4], grad[4][4];
    unsigned reads, lodm;
} container_seen;
static uint32_t container_sample(void *data, unsigned sampler, unsigned plane, const float c[3],
                                 unsigned dim)
{
    const struct sgx535_sim *sim = data;
    (void)sampler, (void)plane;
    CHECK(dim == 2 && sim->smp_pixel < 4);
    container_seen.lodm = sim->smp_lodm;
    memcpy(container_seen.grad[sim->smp_pixel], sim->smp_grad, sizeof(sim->smp_grad));
    container_seen.coord[sim->smp_pixel][0] = c[0];
    container_seen.coord[sim->smp_pixel][1] = c[1];
    container_seen.lod[sim->smp_pixel] = sim->smp_lod;
    container_seen.reads++;
    return UINT32_C(0xff804020);
}
static float container_wrapped(float u, uint8_t mode)
{
    if (mode == SGX535_FS_WRAP_REPEAT)
        return u - floorf(u);
    if (mode == SGX535_FS_WRAP_MIRRORED) {
        const float f = u - 2.0f * floorf(u * 0.5f);
        return f <= 1.0f ? f : 2.0f - f;
    }
    return u;
}
static void container_in_use(void)
{
    static const uint8_t modes[3] = {SGX535_FS_WRAP_HW, SGX535_FS_WRAP_REPEAT,
                                     SGX535_FS_WRAP_MIRRORED};
    static const float lods[] = {-2.0f, 0.0f, 0.75f, 2.5f, 6.0f};
    static const float n[2] = {96.0f, 80.0f}, p[2] = {128.0f, 128.0f};
    static struct sgx535_fs_program prog;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    if (!b)
        return;
    const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                   y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                   tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {x, y}));
    texel_outputs(b, tex);
    unsigned cases = 0;
    for (unsigned m = 0; m < 9; m++)
        for (unsigned form = 0; form < 16; form++) {
            /* 2, 3: whole view (3: no bias); NEGATED: the read negates the varying's coordinates;
             * GAMMA: the unit decodes sRGB, two words a read */
            const unsigned bounded = form % 4u, negated = form / 4u % 2u, gamma = form / 8u;
            struct sgx535_fs_key key = {0};
            b->ir[tex].mod[0] = b->ir[tex].mod[1] = negated ? SGX535_USE_NEG : 0;
            key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
            key.sampler[0].result = gamma ? SGX535_FS_RESULT_U16X4 : SGX535_FS_RESULT_U8X4;
            key.sampler[0].storage = SGX535_FS_RESULT_U8X4;
            key.sampler[0].apron = SGX535_FS_APRON_CONTAINER;
            key.sampler[0].wrap[0] = modes[m % 3u];
            key.sampler[0].wrap[1] = modes[m / 3u];
            key.sampler[0].container_unit_lod = bounded == 3 ? 3u : bounded == 2 ? 1u : 0u;
            CHECK(sgx535_fs_compile(b->ir, b->n, &key, &prog) == SGX535_FS_OK);
            memcpy(code, prog.words, 8u * prog.instruction_count);
            /* no bias: two FMADs before the read (SMP, WDF), or per REPEAT axis its scaled
             * coordinate, two gradients, FFRC and FMAD; the texel alone is the colour's dword */
            CHECK(gamma || negated || bounded != 3 || (m != 0 && m != 4) ||
                  prog.instruction_count == (m ? 10u : 2u) + 2u);
            code[2u * prog.instruction_count] = 0;
            code[2u * prog.instruction_count + 1u] = 0xf8040140u;
            const float lod_k[4] = {bounded == 1 || bounded == 2 ? .5f : 0.0f,
                                    bounded >= 2 ? -1000.0f
                                    : bounded    ? 1.25f
                                                 : 0.0f,
                                    bounded == 1 ? 4.5f : 1000.0f, 15.0f};
            for (unsigned l = 0; l < sizeof(lods) / sizeof(lods[0]); l++) {
                static struct sgx535_sim sim;
                const float step = exp2f(lods[l]);
                memset(&sim, 0, sizeof(sim));
                memset(&container_seen, 0, sizeof(container_seen));
                sim.sample = container_sample, sim.sample_data = &sim;
                for (uint32_t c = 1; c < prog.constant_count; c++) {
                    const struct sgx535_fs_constant *k = &prog.constant[c];
                    const unsigned axis = k->value >> 1 & 1u;
                    sim.sa[c] =
                        k->kind == SGX535_FS_CONSTANT_TEXTURE
                            ? 0x7e000000u | (k->value >> 2) << 2 | gamma << 16
                        : k->kind == SGX535_FS_CONSTANT_TEXSIZE ? sgx535_sim_bits(n[k->value & 1u])
                        : k->kind == SGX535_FS_CONSTANT_LOD ? sgx535_sim_bits(lod_k[k->value & 3u])
                        : k->kind == SGX535_FS_CONSTANT_APRON
                            ? sgx535_sim_bits(
                                  k->value & 1u
                                      ? (key.sampler[0].wrap[axis] ? 1.0f / 128.0f : 0.0f) / p[axis]
                                      : n[axis] / p[axis])
                            : k->value;
                }
                float u[4], v[4];
                for (unsigned q = 0; q < 4; q++) {
                    u[q] = (m % 3u ? 2.3f : .3f) + (float)(q & 1u) * step / n[0];
                    v[q] = (m / 3u ? -1.6f : .4f) + (float)(q >> 1) * step / n[1];
                    sim.pixel[q].pa[prog.iteration[0].pa] = sgx535_sim_bits(negated ? -u[q] : u[q]);
                    sim.pixel[q].pa[prog.iteration[0].pa + 1u] =
                        sgx535_sim_bits(negated ? -v[q] : v[q]);
                }
                CHECK(sgx535_sim_run(&sim, code, prog.instruction_count + 1u));
                CHECK(container_seen.reads == 4u << gamma);
                const float lambda = fminf(lod_k[2], fmaxf(lod_k[1], lods[l] + lod_k[0]));
                for (unsigned q = 0; q < 4; q++) {
                    const float want[2] = {
                        container_wrapped(u[q], key.sampler[0].wrap[0]) * n[0] / p[0] +
                            (key.sampler[0].wrap[0] ? 1.0f / 128.0f : 0.0f) / p[0],
                        container_wrapped(v[q], key.sampler[0].wrap[1]) * n[1] / p[1] +
                            (key.sampler[0].wrap[1] ? 1.0f / 128.0f : 0.0f) / p[1]};
                    /* the unclamped HW axis is the unit's to clamp */
                    for (unsigned a = 0; a < 2; a++)
                        CHECK(fabsf(container_seen.coord[q][a] - want[a]) < 1e-5f);
                    if (container_seen.lodm == 2)
                        CHECK(fabsf(container_seen.lod[q] - lambda) < 1.0f / 64.0f);
                    else if (container_seen.lodm == 1) /* the bias; the unit's rho at P */
                        CHECK(fabsf(container_seen.lod[q] - lod_k[0]) < 1e-6f);
                }
                CHECK(container_seen.lodm == (bounded == 3             ? m == 0 ? 0u : 3u
                                              : bounded == 2 && m == 0 ? 1u
                                                                       : 2u));
                for (unsigned q = 0; container_seen.lodm == 3 && q < 4; q++) {
                    /* the unwrapped coordinates' gradients at N/P: GL's rho at N */
                    const float *d = container_seen.grad[q];
                    const float rx = hypotf(d[0] * p[0], d[2] * p[1]),
                                ry = hypotf(d[1] * p[0], d[3] * p[1]);
                    CHECK(fabsf(log2f(fmaxf(rx, ry)) - lambda) < 1e-3f);
                }
                if (container_seen.lodm < 2) { /* mode 0: no bias to add, lod 0 */
                    float (*t)[2] = container_seen.coord;
                    const float rx = hypotf((t[1][0] - t[0][0]) * p[0], (t[1][1] - t[0][1]) * p[1]),
                                ry = hypotf((t[2][0] - t[0][0]) * p[0], (t[2][1] - t[0][1]) * p[1]);
                    CHECK(fabsf(log2f(fmaxf(rx, ry)) + container_seen.lod[0] - lambda) < 1e-3f);
                }
                cases++;
            }
        }
    CHECK(cases == 9u * 16u * (unsigned)(sizeof(lods) / sizeof(lods[0])));
    b->ir[tex].mod[0] = b->ir[tex].mod[1] = 0;
    /* what the container read refuses: compare, a 3D read, explicit LOD */
    struct sgx535_fs_key key = {0};
    key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
    key.sampler[0].result = SGX535_FS_RESULT_U8X4;
    key.sampler[0].apron = SGX535_FS_APRON_CONTAINER;
    key.sampler[0].wrap[0] = SGX535_FS_WRAP_REPEAT;
    b->n = 0;
    const uint16_t x2 = add(b, I(.op = SGX535_FS_INPUT)),
                   y2 = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                   l2 = add(b, I(.op = SGX535_FS_UNIFORM)),
                   t2 = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .comp = SGX535_FS_TEX_LOD,
                                 .src = {x2, y2, l2}));
    texel_outputs(b, t2);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &prog) == SGX535_FS_ERR_UNSUPPORTED);
    free(b);
}

/* A gamma read is two words, B G and R A: every form of the 2D read with a LOD of its own keeps
 * both beside other live values. HOLES of the values before the read die at it, each between two
 * that live on, so that a single register is what the read finds first. */
static const float gamma_texel[4] = {0.125f, 0.625f, 0.25f, 0.75f};
static uint32_t gamma_sample(void *data, unsigned sampler, unsigned plane, const float c[3],
                             unsigned dim)
{
    (void)data, (void)sampler, (void)c, (void)dim;
    return (uint32_t)lrintf(65535.0f * gamma_texel[plane ? 0 : 2]) |
           (uint32_t)lrintf(65535.0f * gamma_texel[plane ? 3 : 1]) << 16;
}
static void gamma_beside_values(void)
{
    static const struct {
        uint8_t apron, wrap, unit_lod, fractional, lodm;
    } forms[] = {
        {SGX535_FS_APRON_CONTAINER, SGX535_FS_WRAP_HW, 3, 0, 0},
        {SGX535_FS_APRON_CONTAINER, SGX535_FS_WRAP_HW, 1, 0, 1},
        {SGX535_FS_APRON_CONTAINER, SGX535_FS_WRAP_REPEAT, 3, 0, 3},
        {SGX535_FS_APRON_CONTAINER, SGX535_FS_WRAP_HW, 0, 0, 2},
        {0, SGX535_FS_WRAP_HW, 0, 1, 2},
    };
    static struct sgx535_fs_program prog;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned form = 0; form < sizeof(forms) / sizeof(*forms); form++)
        for (unsigned holes = 0; holes <= 4; holes++) {
            enum { VALUES = 9 };
            struct sgx535_fs_key key = {0};
            uint16_t live[VALUES], out[4];
            key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 4, 0};
            key.sampler[0].result = SGX535_FS_RESULT_U16X4;
            key.sampler[0].storage = SGX535_FS_RESULT_U8X4;
            key.sampler[0].apron = forms[form].apron;
            key.sampler[0].wrap[0] = key.sampler[0].wrap[1] = forms[form].wrap;
            key.sampler[0].container_unit_lod = forms[form].unit_lod;
            key.sampler[0].fractional_lod_clamp = forms[form].fractional;
            b->n = 0;
            const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                           y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                           z = add(b, I(.op = SGX535_FS_INPUT, .comp = 2));
            for (unsigned k = 0; k < VALUES; k++)
                live[k] = op2(b, SGX535_FS_MUL, z, constf(b, 0.03125f * (float)(k + 1u)));
            uint16_t spent = z;
            for (unsigned k = 0; k < holes; k++)
                spent = op2(b, SGX535_FS_ADD, spent, live[2u * k + 1u]);
            const uint16_t tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {x, y}));
            for (unsigned k = 0; k < 4; k++)
                out[k] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex}));
            for (unsigned k = 0; k < VALUES; k++)
                if (!(k & 1u) || k >= 2u * holes)
                    out[k % 4u] = op2(b, SGX535_FS_ADD, out[k % 4u], live[k]);
            out[3] = op2(b, SGX535_FS_ADD, out[3], spent);
            outputs(b, out[0], out[1], out[2], out[3]);
            CHECK(sgx535_fs_compile(b->ir, b->n, &key, &prog) == SGX535_FS_OK);
            CHECK(prog.color_form == SGX535_FS_COLOR_FLOAT);
            memcpy(code, prog.words, 8u * prog.instruction_count);
            code[2u * prog.instruction_count] = 0;
            code[2u * prog.instruction_count + 1u] = 0xf8040140u;
            static struct sgx535_sim sim;
            memset(&sim, 0, sizeof(sim));
            sim.sample = gamma_sample;
            for (uint32_t c = 1; c < prog.constant_count; c++) {
                const struct sgx535_fs_constant *k = &prog.constant[c];
                sim.sa[c] = k->kind == SGX535_FS_CONSTANT_LITERAL ? k->value
                            : k->kind == SGX535_FS_CONSTANT_TEXTURE ||
                                    k->kind == SGX535_FS_CONSTANT_TEXTURE_LOD
                                ? 0x7e000000u | (k->value & 0xf0u) | 1u << 16
                                : sgx535_sim_bits(1.0f);
            }
            for (unsigned q = 0; q < 4; q++) {
                const float in[4] = {.25f + .125f * (float)(q & 1u), .25f + .125f * (float)(q >> 1),
                                     .5f + .25f * (float)q, 1.0f};
                for (unsigned c = 0; c < prog.iteration[0].dwords; c++)
                    sim.pixel[q].pa[prog.iteration[0].pa + c] = sgx535_sim_bits(in[c]);
            }
            CHECK(sgx535_sim_run(&sim, code, prog.instruction_count + 1u));
            unsigned reads = 0;
            for (uint32_t i = 0; i < prog.instruction_count; i++)
                reads += code[2u * i + 1u] >> 27 == 28u;
            CHECK(reads == 1);
            CHECK(sim.smp_lodm == forms[form].lodm);
            for (unsigned q = 0; q < 4; q++) {
                const float at = .5f + .25f * (float)q;
                float want[4];
                memcpy(want, gamma_texel, sizeof(want));
                want[3] += at;
                for (unsigned k = 0; k < VALUES; k++)
                    want[(k & 1u) && k < 2u * holes ? 3u : k % 4u] +=
                        at * 0.03125f * (float)(k + 1u);
                for (unsigned c = 0; c < 4; c++)
                    CHECK(fabsf(body_channel(&prog, &sim.pixel[q], c) - want[c]) < 1e-4f);
            }
        }
    free(b);
}

/* A stride chain's read inside uniform control flow: the unit's of one level, and USE's. */
static void native_stride_single_level_in_flow(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {0};
    static struct sgx535_fs_program p;
    CHECK(b != NULL);
    if (!b)
        return;
    key.varying[0].components = 2;
    key.sampler[0].result = SGX535_FS_RESULT_U8X4;
    const uint16_t u = add(b, I(.op = SGX535_FS_INPUT)),
                   v = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                   q = add(b, I(.op = SGX535_FS_UNIFORM));
    add(b, I(.op = SGX535_FS_IF, .src = {q}));
    const uint16_t t = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {u, v}));
    add(b, I(.op = SGX535_FS_ENDIF));
    const uint16_t c = add(b, I(.op = SGX535_FS_TEXC, .src = {t}));
    outputs(b, c, c, c, c);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK);
    key.sampler[0].stride_levels = 8;
    key.sampler[0].stride_mip_linear = key.sampler[0].linear = 1;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK && p.uses_derivatives);
    free(b);
}

/* ---- reads that make their level or filter in USE, inside uniform control flow ------------- */
/* Every form of them, with a coordinate scale of its own in each arm and each round: a pixel gets
 * bit for bit what the same read gives outside control flow, which the tests of each form hold to
 * GL. The unit's answer depends on the words, the texel and the LOD it is given. */
struct flow_form {
    const char *name;
    struct sgx535_fs_sampler s;
    uint8_t dim, comp, imm;
};
#define CHAIN2D(...) {.linear = 1, .stride_levels = 4, .stride_mip_linear = 1, __VA_ARGS__}
#define DEPTH(...) {.result = SGX535_FS_RESULT_D24S8, .linear = 1, __VA_ARGS__}
#define TWO(...) {.linear = 1, .depth_levels = 1, __VA_ARGS__}
#define VOLUME(filter)                                                                             \
    {.linear = 1,                                                                                  \
     .padded_volume = SGX535_FS_VOLUME_MIP,                                                        \
     .volume_levels = 4,                                                                           \
     .volume_filter = filter}
static const struct flow_form flow_forms[] = {
    {"lod_select",
     {.result = SGX535_FS_RESULT_U16X4,
      .storage = SGX535_FS_RESULT_U8X4,
      .decode = SGX535_FS_DECODE_ALWAYS,
      .decode_linear = 1,
      .linear = 1,
      .lod_select = 1},
     2,
     0,
     0},
    {"two filters, min", TWO(.depth_min_linear = 1), 2, 0, 0},
    {"two filters, mag", TWO(.depth_mag_linear = 1), 2, 0, 0},
    {"two filters, bias", TWO(.depth_mag_linear = 1, .depth_mip = 1), 2, SGX535_FS_TEX_BIAS, 0},
    {"two filters, border", TWO(.depth_min_linear = 1, .wrap = {SGX535_FS_WRAP_CLAMP, 1}), 2, 0, 0},
    {"two filters, F32X4", TWO(.result = SGX535_FS_RESULT_F32X4, .depth_min_linear = 1), 2, 0, 0},
    {"two filters, F16X4", TWO(.result = SGX535_FS_RESULT_F16X4, .depth_mag_linear = 1), 2, 0, 0},
    {"two filters, compare", DEPTH(.depth_levels = 1, .depth_min_linear = 1, .compare = 4), 2, 0,
     1},
    {"chain, nearest", CHAIN2D(.stride_spatial_linear = 0), 2, 0, 0},
    {"chain, linear", CHAIN2D(.stride_spatial_linear = 1), 2, 0, 0},
    {"chain, border",
     CHAIN2D(.stride_spatial_linear = 1, .wrap = {SGX535_FS_WRAP_BORDER, SGX535_FS_WRAP_BORDER}), 2,
     0, 0},
    {"chain, bias", CHAIN2D(.stride_spatial_linear = 1), 2, SGX535_FS_TEX_BIAS, 0},
    {"depth chain, base", DEPTH(.depth_levels = 4, .depth_mag_linear = 1), 2, 0, 0},
    {"depth chain, nearest", DEPTH(.depth_levels = 4, .depth_mip = 1), 2, 0, 0},
    {"depth chain, linear", DEPTH(.depth_levels = 4, .depth_mip = 2, .depth_min_linear = 1), 2, 0,
     0},
    {"depth chain, compare", DEPTH(.depth_levels = 4, .depth_mip = 2, .compare = 7), 2, 0, 1},
    {"depth chain, bias", DEPTH(.depth_levels = 4, .depth_mip = 1, .compare = 2), 2,
     SGX535_FS_TEX_BIAS, 1},
    {"levels, U8X4", {.stride_levels = 4}, 2, 0, 0},
    {"levels, bias", {.stride_levels = 4}, 2, SGX535_FS_TEX_BIAS, 0},
    {"levels, F16X4", {.result = SGX535_FS_RESULT_F16X4, .stride_levels = 4}, 2, 0, 0},
    {"levels, F32X4", {.result = SGX535_FS_RESULT_F32X4, .stride_levels = 4}, 2, 0, 0},
    {"volume, min", {.linear = 1, .padded_volume = SGX535_FS_VOLUME_MIN_LINEAR}, 3, 0, 0},
    {"volume, mag", {.linear = 1, .padded_volume = SGX535_FS_VOLUME_MAG_LINEAR}, 3, 0, 0},
    {"volume mips, nearest", VOLUME(0), 3, 0, 0},
    {"volume mips, linear", VOLUME(7), 3, 0, 0},
    {"volume mips, bias", VOLUME(4), 3, SGX535_FS_TEX_BIAS, 0},
    {"cube, filter", {.padded_cube = SGX535_FS_PADDED_FILTER, .padded_levels = 1}, 3, 0, 0},
    {"cube, filter, bias",
     {.padded_cube = SGX535_FS_PADDED_FILTER, .padded_levels = 1},
     3,
     SGX535_FS_TEX_BIAS,
     0},
    {"cube, chain", {.padded_cube = SGX535_FS_PADDED_CHAIN, .padded_levels = 4}, 3, 0, 0},
    {"cube, base",
     {.padded_cube = SGX535_FS_PADDED_POT_BASE, .padded_levels = 5, .padded_first = 1},
     3,
     0,
     0},
    {"cube, base, bias",
     {.padded_cube = SGX535_FS_PADDED_POT_BASE, .padded_levels = 5, .padded_first = 1},
     3,
     SGX535_FS_TEX_BIAS,
     0},
};
#undef CHAIN2D
#undef DEPTH
#undef TWO
#undef VOLUME
enum flow_shape {
    FLOW_NONE,   /* the read alone, under the first scale */
    FLOW_ARMS,   /* if (u0) read 1, else read 2 */
    FLOW_NESTED, /* if (u1) { if (u0) read 1, else read 2 } else a constant */
    FLOW_BEHIND, /* if (u0) read 1; read 2 behind it */
    FLOW_KILLED, /* ARMS behind a discard of one pixel */
    FLOW_LOOP,   /* two rounds, read 1, then read 2 */
    FLOW_ROUNDS, /* two rounds, whose if takes read 1, then read 2 */
    FLOW_LAST,   /* one or two rounds, whose last read is used behind the loop */
    FLOW_SHAPES
};
/* uniforms: u0, u1 the ifs, u2, u3 the two scales, u4 the rounds, u5 the weight of what was read
 * before, u6 zero */
static void flow_channels(struct builder *b, uint16_t tex, uint16_t out[4])
{
    for (unsigned k = 0; k < 4; k++)
        out[k] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex}));
}
static uint16_t flow_tex(struct builder *b, const struct flow_form *f, const uint16_t in[4],
                         uint16_t scale)
{
    struct sgx535_fs_instruction t = {
        .op = SGX535_FS_TEX, .dim = f->dim, .comp = f->comp, .imm = f->imm};
    unsigned n = 0;
    /* a direction scaled whole is the same direction */
    for (; n < f->dim; n++)
        t.src[n] = n && f->s.padded_cube ? in[n] : op2(b, SGX535_FS_MUL, in[n], scale);
    if (f->comp)
        t.src[n++] = in[3];
    if (f->imm)
        t.src[n] = in[3];
    return add(b, t);
}
static void flow_keep(struct builder *b, const uint16_t v[4], uint16_t weight)
{
    for (uint16_t k = 0; k < 4; k++) {
        const uint16_t old = add(b, I(.op = SGX535_FS_LOAD, .index = k));
        add(b, I(.op = SGX535_FS_STORE, .index = k,
                 .src = {op2(b, SGX535_FS_ADD, op2(b, SGX535_FS_MUL, old, weight), v[k])}));
    }
}
/* DIVERGENT marks the loop as one that pixels leave by themselves. */
static void flow_program(struct builder *b, const struct flow_form *f, enum flow_shape shape,
                         uint32_t divergent)
{
    uint16_t in[4], u[7], v[4];
    b->n = 0;
    for (unsigned k = 0; k < 4; k++)
        in[k] = add(b, I(.op = SGX535_FS_INPUT, .comp = (uint8_t)k));
    for (uint16_t k = 0; k < 7; k++)
        u[k] = add(b, I(.op = SGX535_FS_UNIFORM, .index = k));
    const uint16_t zero = constf(b, 0), one = constf(b, 1);
    if (shape == FLOW_KILLED)
        add(b, I(.op = SGX535_FS_KILL, .src = {op2(b, SGX535_FS_SLT, in[0], constf(b, 0.26f))}));
    if (shape != FLOW_NONE)
        for (uint16_t k = 0; k < 5; k++)
            add(b, I(.op = SGX535_FS_STORE, .index = k, .src = {zero}));
    switch (shape) {
    case FLOW_NONE:
        flow_channels(b, flow_tex(b, f, in, u[2]), v);
        break;
    case FLOW_NESTED:
        add(b, I(.op = SGX535_FS_IF, .src = {u[1]}));
        /* fallthrough */
    case FLOW_ARMS:
    case FLOW_KILLED:
    case FLOW_BEHIND:
        add(b, I(.op = SGX535_FS_IF, .src = {u[0]}));
        flow_channels(b, flow_tex(b, f, in, u[2]), v);
        flow_keep(b, v, u[5]);
        if (shape == FLOW_BEHIND)
            add(b, I(.op = SGX535_FS_ENDIF));
        else
            add(b, I(.op = SGX535_FS_ELSE));
        flow_channels(b, flow_tex(b, f, in, u[3]), v);
        flow_keep(b, v, u[5]);
        if (shape != FLOW_BEHIND)
            add(b, I(.op = SGX535_FS_ENDIF));
        if (shape == FLOW_NESTED) {
            add(b, I(.op = SGX535_FS_ELSE));
            for (uint16_t k = 0; k < 4; k++)
                add(b, I(.op = SGX535_FS_STORE, .index = k, .src = {one}));
            add(b, I(.op = SGX535_FS_ENDIF));
        }
        break;
    case FLOW_LAST: {
        add(b, I(.op = SGX535_FS_STORE, .index = 5, .src = {u[2]}));
        add(b, I(.op = SGX535_FS_LOOP, .imm = divergent));
        const uint16_t scale = add(b, I(.op = SGX535_FS_LOAD, .index = 5)),
                       round =
                           op2(b, SGX535_FS_ADD, add(b, I(.op = SGX535_FS_LOAD, .index = 4)), one),
                       tex = flow_tex(b, f, in, scale);
        add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, round, u[4])}));
        add(b, I(.op = SGX535_FS_BREAK));
        add(b, I(.op = SGX535_FS_ENDIF));
        add(b, I(.op = SGX535_FS_STORE, .index = 5, .src = {u[3]}));
        add(b, I(.op = SGX535_FS_STORE, .index = 4, .src = {round}));
        add(b, I(.op = SGX535_FS_ENDLOOP));
        flow_channels(b, tex, v);
        break;
    }
    default: {
        uint16_t scale;
        add(b, I(.op = SGX535_FS_STORE, .index = 5, .src = {u[2]}));
        add(b, I(.op = SGX535_FS_LOOP, .imm = divergent));
        const uint16_t round = add(b, I(.op = SGX535_FS_LOAD, .index = 4));
        add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, round, u[4])}));
        add(b, I(.op = SGX535_FS_BREAK));
        add(b, I(.op = SGX535_FS_ENDIF));
        if (shape == FLOW_ROUNDS) {
            add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SLT, round, one)}));
            flow_channels(b, flow_tex(b, f, in, u[2]), v);
            flow_keep(b, v, u[5]);
            add(b, I(.op = SGX535_FS_ELSE));
            scale = u[3];
        } else
            scale = add(b, I(.op = SGX535_FS_LOAD, .index = 5));
        flow_channels(b, flow_tex(b, f, in, scale), v);
        flow_keep(b, v, u[5]);
        if (shape == FLOW_ROUNDS)
            add(b, I(.op = SGX535_FS_ENDIF));
        add(b, I(.op = SGX535_FS_STORE, .index = 5, .src = {u[3]}));
        add(b, I(.op = SGX535_FS_STORE, .index = 4, .src = {op2(b, SGX535_FS_ADD, round, one)}));
        add(b, I(.op = SGX535_FS_ENDLOOP));
    }
    }
    for (uint16_t k = 0; k < 4; k++) {
        if (shape != FLOW_NONE && shape != FLOW_LAST)
            v[k] = add(b, I(.op = SGX535_FS_LOAD, .index = k));
        v[k] = op2(b, SGX535_FS_ADD, v[k], u[6]);
    }
    outputs(b, v[0], v[1], v[2], v[3]);
}
static float flow_cap = 64; /* the draw's */
struct flow_unit {
    const struct sgx535_sim *sim;
    uint8_t result;
    uint32_t seen; /* the words' marks: a bit for each level, and for the plain words */
};
static uint32_t flow_sample(void *data, unsigned sampler, unsigned plane, const float c[3],
                            unsigned dim)
{
    struct flow_unit *u = data;
    uint32_t h = 2166136261u, v = 0;
    h = (h ^ (sampler << 2 | plane)) * 16777619u;
    for (unsigned k = 0; k < dim; k++)
        h = (h ^ (uint32_t)(int32_t)floorf(c[k] * 64.0f)) * 16777619u;
    h = (h ^ sgx535_sim_bits(u->sim->smp_lodm ? u->sim->smp_lod : 0.5f)) * 16777619u;
    h ^= h >> 15, h *= 2246822519u, h ^= h >> 13;
    u->seen |= 1u << (sampler & 31u);
    if (u->result == SGX535_FS_RESULT_F32X4)
        return sgx535_sim_bits((float)(h & 0xffffu) / 65536.0f);
    if (u->result == SGX535_FS_RESULT_F16X4)
        for (unsigned k = 0; k < 2; k++)
            v |= (uint32_t)sgx535_fs_f32_to_f16(
                     sgx535_sim_bits((float)(h >> 16u * k & 1023u) / 1024.0f))
                 << 16u * k;
    return u->result == SGX535_FS_RESULT_F16X4 ? v : h;
}
static uint32_t flow_word(const struct sgx535_fs_constant *k, const float uniform[7])
{
    static const float lod[4] = {0.25f, -1000.0f, 1000.0f, 3.875f};
    const uint32_t v = k->value, planes = v & 12u;
    switch (k->kind) {
    case SGX535_FS_CONSTANT_LITERAL:
        return v;
    case SGX535_FS_CONSTANT_UNIFORM:
        return sgx535_sim_bits(uniform[v]);
    case SGX535_FS_CONSTANT_LOOP_CAP:
        return sgx535_sim_bits(flow_cap);
    case SGX535_FS_CONSTANT_TEXTURE:
    case SGX535_FS_CONSTANT_TEXTURE_LOD:
        return 0x7e000000u | planes;
    case SGX535_FS_CONSTANT_TEXTURE_DECODE:
        return 0x7e000000u | 1u << 4 | planes;
    case SGX535_FS_CONSTANT_TEXTURE_LEVEL0:
        return 0x7e000000u | 2u << 4 | planes;
    case SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL:
        return 0x7e000000u | (16u + (v >> 4 & 15u)) << 4 | planes;
    case SGX535_FS_CONSTANT_TEXSIZE:
        return sgx535_sim_bits((v & 3u) == 3u ? 3.0f : 16.0f);
    case SGX535_FS_CONSTANT_LEVEL_SIZE:
        return sgx535_sim_bits((float)(16u >> (v >> 1 & 15u)));
    case SGX535_FS_CONSTANT_LOD:
        return sgx535_sim_bits(lod[v & 3u]);
    case SGX535_FS_CONSTANT_BORDER:
        return sgx535_sim_bits(0.25f * (float)(v & 3u));
    case SGX535_FS_CONSTANT_CUBE_SCALE:
        return sgx535_sim_bits(v & 1u ? 2.0f / (float)(16u >> (v >> 1 & 15u))
                                      : (float)(15u >> (v >> 1 & 15u)));
    case SGX535_FS_CONSTANT_VOLUME_SCALE:
        return sgx535_sim_bits((v & 3u) == 0   ? 15.0f / 16.0f
                               : (v & 3u) == 1 ? 0.5f / 16.0f
                               : (v & 3u) == 2 ? 14.5f / 16.0f
                                               : 1.0f / 16.0f);
    default:
        CHECK(false);
        return 0;
    }
}
/* P on one quad; INVALID: a mask of the pixels without coverage. The marks of the words read. */
static uint32_t flow_run(const struct sgx535_fs_program *p, uint8_t result, const float uniform[7],
                         unsigned invalid, float out[4][4], unsigned *killed)
{
    static struct sgx535_sim sim;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    struct flow_unit unit = {.sim = &sim, .result = result};
    memset(&sim, 0, sizeof(sim));
    sim.sample = flow_sample, sim.sample_data = &unit;
    for (uint32_t c = 1; c < p->constant_count; c++)
        sim.sa[c] = flow_word(&p->constant[c], uniform);
    for (unsigned q = 0; q < 4; q++) {
        const float x = (float)(q & 1u), y = (float)(q >> 1);
        const float in[4] = {0.25f + 0.03f * x + 0.004f * y, 0.31f + 0.005f * x + 0.028f * y,
                             0.43f - 0.01f * x + 0.02f * y, 0.5f};
        sim.invalid[q] = invalid >> q & 1u;
        /* nothing is read that was not written */
        for (unsigned k = 0; k < 128; k++)
            sim.pixel[q].r[k] = 0x7fc0a5a4u;
        for (unsigned k = 0; k < p->iteration[0].dwords; k++)
            sim.pixel[q].pa[p->iteration[0].pa + k] = sgx535_sim_bits(in[k]);
    }
    memcpy(code, p->words, 8u * p->instruction_count);
    code[2u * p->instruction_count] = 0;
    code[2u * p->instruction_count + 1u] = 0xf8040140u;
    const bool ran = sgx535_sim_run(&sim, code, p->instruction_count + 1u);
    CHECK(ran);
    if (!ran)
        fprintf(stderr, "%s\n", sim.error);
    *killed = 0;
    for (unsigned q = 0; q < 4; q++) {
        if ((p->kill != 0xffu && sim.pixel[q].r[p->kill]) || (p->kill_pred && !sim.pixel[q].p[1]))
            *killed |= 1u << q;
        for (unsigned c = 0; c < 4; c++)
            out[q][c] = sgx535_sim_f32(sim.pixel[q].r[p->color[c].number]);
    }
    return unit.seen;
}
static void level_reads_in_uniform_flow(void)
{
    static const unsigned masks[] = {0, 8, 6, 14, 7};
    static struct sgx535_fs_program flat, p;
    struct builder *b = calloc(1, sizeof(*b));
    unsigned compared = 0, forms = 0;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned n = 0; n < sizeof(flow_forms) / sizeof(*flow_forms); n++) {
        const struct flow_form *f = &flow_forms[n];
        struct sgx535_fs_key key = {.varying = {{SGX535_FS_SMOOTH, 4, 0}}};
        float uniform[7] = {1, 1, 0.5f, 5.0f, 2, 0.5f, 0}, value[2][4][4], got[4][4];
        uint32_t seen[2], all;
        unsigned killed;
        key.sampler[0] = f->s;
        flow_program(b, f, FLOW_NONE, 0);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &flat) == SGX535_FS_OK && !flat.per_instance &&
              flat.color_form == SGX535_FS_COLOR_FLOAT && flat.uses_derivatives &&
              !flat.level_in_flow);
        for (unsigned k = 0; k < 2; k++) {
            uniform[2] = k ? 5.0f : 0.5f;
            seen[k] = flow_run(&flat, f->s.result, uniform, 0, value[k], &killed);
        }
        uniform[2] = 0.5f;
        CHECK(memcmp(value[0], value[1], sizeof(value[0]))); /* the scale changes the read */
        for (unsigned shape = FLOW_ARMS; shape < FLOW_SHAPES; shape++) {
            const bool loop = shape >= FLOW_LOOP, last = shape == FLOW_LAST;
            flow_program(b, f, shape, 0);
            const enum sgx535_fs_status status = sgx535_fs_compile(b->ir, b->n, &key, &p);
            CHECK(status == SGX535_FS_OK && !p.per_instance && p.uses_derivatives &&
                  p.level_in_flow && p.color_form == SGX535_FS_COLOR_FLOAT);
            if (status != SGX535_FS_OK) {
                fprintf(stderr, "%s, shape %u: %s\n", f->name, shape, p.reason);
                continue;
            }
            forms++;
            for (unsigned way = 0; way < (shape == FLOW_NESTED ? 4u : 2u); way++)
                for (unsigned m = 0; m < sizeof(masks) / sizeof(*masks); m++) {
                    uniform[0] = way & 1u ? 0.0f : 1.0f, uniform[1] = way & 2u ? 0.0f : 1.0f;
                    uniform[4] = loop && way ? 1.0f : 2.0f;
                    all = flow_run(&p, f->s.result, uniform, masks[m], got, &killed);
                    CHECK(killed == (shape == FLOW_KILLED ? 5u : 0u));
                    const bool both = (loop || shape == FLOW_BEHIND) && !way,
                               second = last ? !way : both || (!loop && way & 1u), none = way & 2u;
                    /* every level's words are read, whichever is taken */
                    CHECK(all == (none ? 0u : both ? seen[0] | seen[1] : seen[second]));
                    for (unsigned q = 0; q < 4; q++)
                        for (unsigned c = 0; c < 4 && !(masks[m] >> q & 1u); c++) {
                            const float first = value[0][q][c],
                                        want = none            ? 1.0f
                                               : both && !last ? sgx535_sim_multiply_add(
                                                                     first, 0.5f, value[1][q][c])
                                               : second        ? value[1][q][c]
                                                               : first;
                            CHECK(!memcmp(&got[q][c], &want, sizeof(want)));
                            compared++;
                        }
                }
            /* two rounds that the cap ends after one, in the pixels without coverage too */
            flow_cap = 1;
            uniform[0] = uniform[1] = 1, uniform[4] = 2;
            for (unsigned m = 0; loop && m < sizeof(masks) / sizeof(*masks); m++) {
                all = flow_run(&p, f->s.result, uniform, masks[m], got, &killed);
                CHECK(!killed && all == seen[0]);
                for (unsigned q = 0; q < 4; q++)
                    CHECK(masks[m] >> q & 1u || !memcmp(got[q], value[0][q], sizeof(got[q])));
            }
            flow_cap = 64;
        }
        /* the same read in a per-pixel loop, and in a uniform if inside one */
        for (unsigned shape = FLOW_LOOP; shape < FLOW_SHAPES; shape++) {
            flow_program(b, f, shape, 1);
            CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_ERR_UNSUPPORTED &&
                  !strcmp(p.reason, "varying loop effect or flow"));
        }
    }
    if (!dump)
        printf("level reads in uniform flow: %u programs, %u channels compared\n", forms, compared);
    free(b);
}
/* State words made in one arm must not serve a read behind it: sample_state_valid says so. */
static void state_words_end_at_a_join(void)
{
    static struct sgx535_fs_program p, joined;
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {.varying = {{SGX535_FS_SMOOTH, 4, 0}}};
    uint32_t read = 0;
    CHECK(b != NULL);
    if (!b)
        return;
    const struct flow_form *f = &flow_forms[8]; /* a chain, whose words lie in temporaries */
    key.sampler[0] = f->s;
    flow_program(b, f, FLOW_NONE, 0);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK);
    while (read < p.instruction_count &&
           (p.words[2u * read + 1u] >> 27 != 28 ||
            src1(p.words[2u * read], p.words[2u * read + 1u]).kind != K_R))
        read++;
    CHECK(read < p.instruction_count);
    /* a branch at the program's start: to the read, past the moves of its words, then to the next
     * instruction */
    for (unsigned k = 0; k < 2 && read < p.instruction_count; k++) {
        joined = p;
        memmove(joined.words + 2, p.words, 8u * p.instruction_count);
        joined.instruction_count++;
        joined.words[0] = k ? 1u : read + 1u, joined.words[1] = 31u << 27 | 1u << 6;
        CHECK(use_branch(joined.words) && sample_state_valid(&joined) == (k == 1u));
    }
    free(b);
}

static void stride_linear_mip_in_use(void)
{
    static const float lods[] = {-2.0f, 0.0f, 0.25f, 0.5f, 1.0f, 1.75f, 4.5f, 7.99f, 8.0f, 10.0f};
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {0};
    static struct sgx535_fs_program p;
    static uint32_t code[2u * (SGX535_FS_MAX_WORDS / 2u + 1u)];
    CHECK(b != NULL);
    if (!b)
        return;
    key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
    key.sampler[0].stride_levels = 8;
    key.sampler[0].stride_mip_linear = 1;
    key.sampler[0].linear = 1;
    key.sampler[0].result = SGX535_FS_RESULT_U8X4;
    const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                   y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                   tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {x, y}));
    texel_outputs(b, tex);
    for (unsigned scenario = 0; scenario < 4; scenario++) {
        const bool wrapped = scenario & 1u, bounded = scenario & 2u;
        key.sampler[0].wrap[0] = key.sampler[0].wrap[1] =
            wrapped ? SGX535_FS_WRAP_REPEAT : SGX535_FS_WRAP_HW;
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK);
        memcpy(code, p.words, 8u * p.instruction_count);
        code[2u * p.instruction_count] = 0;
        code[2u * p.instruction_count + 1u] = 0xf8040140u;
        for (unsigned n = 0; n < sizeof(lods) / sizeof(lods[0]); n++) {
            static struct sgx535_sim sim;
            const float step = exp2f(lods[n]);
            const float biased = lods[n] + (bounded ? .5f : 0.0f);
            const float clamped = bounded ? fminf(6.5f, fmaxf(1.25f, biased)) : biased;
            const float level = fminf(7.0f, fmaxf(0.0f, clamped));
            const unsigned lo = (unsigned)floorf(level), hi = lo < 7 ? lo + 1u : lo;
            const float fraction = level - floorf(level);
            memset(&sim, 0, sizeof(sim));
            sim.sample = chain_read;
            for (uint32_t c = 1; c < p.constant_count; c++) {
                const struct sgx535_fs_constant *k = &p.constant[c];
                sim.sa[c] =
                    k->kind == SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL
                        ? 0x7e000000u | (k->value >> 4 & 15u) << 4
                    : k->kind == SGX535_FS_CONSTANT_TEXSIZE
                        ? sgx535_sim_bits(k->value & 3u ? 277.0f : 257.0f)
                    : k->kind == SGX535_FS_CONSTANT_LOD
                        ? sgx535_sim_bits((k->value & 3u) == 0u   ? (bounded ? .5f : 0.0f)
                                          : (k->value & 3u) == 1u ? (bounded ? 1.25f : 0.0f)
                                          : (k->value & 3u) == 2u ? (bounded ? 6.5f : 1000.0f)
                                                                  : 15.0f)
                        : k->value;
            }
            for (unsigned q = 0; q < 4; q++) {
                sim.pixel[q].pa[p.iteration[0].pa] =
                    sgx535_sim_bits((wrapped ? 1.25f : .25f) + (float)(q & 1u) * step / 257.0f);
                sim.pixel[q].pa[p.iteration[0].pa + 1u] =
                    sgx535_sim_bits(.25f + (float)(q >> 1) * step / 277.0f);
            }
            CHECK(sgx535_sim_run(&sim, code, p.instruction_count + 1u));
            for (unsigned q = 0; q < 4; q++)
                for (unsigned c = 0; c < 4; c++) {
                    const float a = (float)(c == 0   ? chain_texel[c] + lo * 16u
                                            : c == 1 ? chain_texel[c] - lo * 8u
                                                     : chain_texel[c]);
                    const float z = (float)(c == 0   ? chain_texel[c] + hi * 16u
                                            : c == 1 ? chain_texel[c] - hi * 8u
                                                     : chain_texel[c]);
                    const float want = (a + fraction * (z - a)) / 255.0f;
                    CHECK(fabsf(sgx535_sim_f32(sim.pixel[q].r[p.color[c].number]) - want) <
                          1.0f / 512.0f);
                }
        }
    }
    free(b);
}

/* Distinct level/texel colours make both spatial and mip weights observable. */
static uint32_t trilinear_chain_sample(void *data, unsigned level, unsigned plane, const float c[3],
                                       unsigned dim)
{
    (void)data;
    (void)plane;
    (void)dim;
    const unsigned w = (33u >> level) ? 33u >> level : 1u;
    const unsigned h = (17u >> level) ? 17u >> level : 1u;
    const unsigned x = (unsigned)fminf((float)(w - 1u), fmaxf(0.0f, floorf(c[0] * (float)w)));
    const unsigned y = (unsigned)fminf((float)(h - 1u), fmaxf(0.0f, floorf(c[1] * (float)h)));
    const unsigned red = (level * 19u + x * 3u + y * 5u) % 251u;
    const unsigned green = (level * 11u + x * 7u + y * 2u) % 251u;
    const unsigned blue = (level * 5u + x + y * 9u) % 251u;
    return UINT32_C(0xff000000) | red << 16 | green << 8 | blue;
}

static void trilinear_level_reference(unsigned level, float u, float v, unsigned wrap_mode,
                                      float out[4])
{
    const unsigned w = (33u >> level) ? 33u >> level : 1u;
    const unsigned h = (17u >> level) ? 17u >> level : 1u;
    if (wrap_mode == SGX535_FS_WRAP_CLAMP) {
        u = fminf(1.0f, fmaxf(0.0f, u));
        v = fminf(1.0f, fmaxf(0.0f, v));
    }
    const float x = u * (float)w - .5f, y = v * (float)h - .5f, fx = x - floorf(x),
                fy = y - floorf(y);
    const float border[4] = {.25f, .5f, .75f, 1.0f};
    memset(out, 0, 4 * sizeof(float));
    for (unsigned q = 0; q < 4; q++) {
        float c[3] = {(floorf(x) + (float)(q & 1u) + .5f) / (float)w,
                      (floorf(y) + (float)(q >> 1) + .5f) / (float)h, 0};
        const bool outside =
            (wrap_mode == SGX535_FS_WRAP_BORDER || wrap_mode == SGX535_FS_WRAP_CLAMP) &&
            (c[0] < 0 || c[0] > 1 || c[1] < 0 || c[1] > 1);
        if (wrap_mode == SGX535_FS_WRAP_REPEAT || wrap_mode == SGX535_FS_WRAP_MIRRORED)
            c[0] = wrapped(c[0], (uint8_t)wrap_mode), c[1] = wrapped(c[1], (uint8_t)wrap_mode);
        const uint32_t packed = trilinear_chain_sample(NULL, level, 0, c, 2);
        const float weight = ((q & 1u) ? fx : 1 - fx) * ((q >> 1) ? fy : 1 - fy);
        for (unsigned ch = 0; ch < 4; ch++) {
            const unsigned shift = ch == 0 ? 16 : ch == 1 ? 8 : ch == 2 ? 0 : 24;
            out[ch] += weight * (outside ? border[ch] : (float)(packed >> shift & 255u) / 255.0f);
        }
    }
}

/* Inside control flow a colour chain is read at the level that the clamps hold it at, by its own
 * words and size, whatever LOD the read has; the reads outside it blend as ever. */
static void held_stride_level_in_flow(void)
{
    static const uint8_t modes[] = {SGX535_FS_TEX_IMPLICIT, SGX535_FS_TEX_BIAS, SGX535_FS_TEX_LOD};
    static const float at[][2] = {{.31f, .43f}, {.77f, .12f}, {.02f, .98f}, {.5f, .5f}};
    static struct sgx535_fs_program p;
    static struct sgx535_sim sim;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned k = 0; k < 2u * sizeof(modes) * 3u; k++) {
        const unsigned level = 1u + k / 6u;
        const bool linear = k & 1u;
        struct sgx535_fs_key key = {.varying = {{SGX535_FS_SMOOTH, 2, 0}}};
        key.sampler[0] = (struct sgx535_fs_sampler){.result = SGX535_FS_RESULT_U8X4,
                                                    .linear = 1,
                                                    .stride_levels = 5,
                                                    .stride_mip_linear = 1,
                                                    .stride_spatial_linear = linear,
                                                    .stride_held = (uint8_t)(level + 1u)};
        b->n = 0;
        const uint16_t u = add(b, I(.op = SGX535_FS_INPUT)),
                       v = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                       q = add(b, I(.op = SGX535_FS_UNIFORM));
        add(b, I(.op = SGX535_FS_IF, .src = {q}));
        const uint16_t t =
            add(b, I(.op = SGX535_FS_TEX, .dim = 2, .comp = modes[k / 2u % 3u], .src = {u, v, q}));
        add(b, I(.op = SGX535_FS_ENDIF));
        texel_outputs(b, t);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK);
        memcpy(code, p.words, p.instruction_count * 8u);
        code[p.instruction_count * 2u] = 0;
        code[p.instruction_count * 2u + 1u] = 0xf8040140u;
        memset(&sim, 0, sizeof(sim));
        sim.sample = trilinear_chain_sample;
        for (uint32_t c = 1; c < p.constant_count; c++) {
            const struct sgx535_fs_constant *n = &p.constant[c];
            const uint32_t of = n->value >> (n->kind == SGX535_FS_CONSTANT_LEVEL_SIZE ? 1 : 4);
            CHECK(n->kind == SGX535_FS_CONSTANT_LITERAL || n->kind == SGX535_FS_CONSTANT_UNIFORM ||
                  ((n->kind == SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL ||
                    n->kind == SGX535_FS_CONSTANT_LEVEL_SIZE) &&
                   (of & 15u) == level));
            sim.sa[c] = n->kind == SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL
                            ? 0x7e000000u | (of & 15u) << 4
                        : n->kind == SGX535_FS_CONSTANT_LEVEL_SIZE
                            ? sgx535_sim_bits((float)((n->value & 1u ? 17u : 33u) >> level))
                        : n->kind == SGX535_FS_CONSTANT_UNIFORM ? sgx535_sim_bits(1)
                                                                : n->value;
        }
        for (unsigned n = 0; n < 4; n++)
            for (unsigned c = 0; c < 2; c++)
                sim.pixel[n].pa[p.iteration[0].pa + c] = sgx535_sim_bits(at[n][c]);
        CHECK(sgx535_sim_run(&sim, code, p.instruction_count + 1u));
        for (unsigned n = 0; n < 4; n++) {
            float want[4];
            const float at3[3] = {at[n][0], at[n][1], 0};
            const uint32_t texel = trilinear_chain_sample(NULL, level, 0, at3, 2);
            trilinear_level_reference(level, at[n][0], at[n][1], SGX535_FS_WRAP_HW, want);
            for (unsigned c = 0; c < 4; c++) {
                static const uint8_t shift[4] = {16, 8, 0, 24};
                const float near = (float)(texel >> shift[c] & 255u) / 255.0f;
                CHECK(fabsf(body_channel(&p, &sim.pixel[n], c) - (linear ? want[c] : near)) <
                      1e-4f);
            }
        }
        /* no clamp holds one level: USE picks it from the gradients, or from the read's own LOD */
        key.sampler[0].stride_held = 0;
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK);
    }
    free(b);
}

static void stride_trilinear_in_use(void)
{
    static const float lods[] = {-1, 0, .25f, 1.5f, 4.5f, 5, 7};
    static const uint8_t wraps[] = {SGX535_FS_WRAP_HW, SGX535_FS_WRAP_REPEAT,
                                    SGX535_FS_WRAP_MIRRORED, SGX535_FS_WRAP_BORDER,
                                    SGX535_FS_WRAP_CLAMP};
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program p;
    static struct sgx535_sim sim;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned w = 0; w < sizeof(wraps) / sizeof(wraps[0]); w++) {
        struct sgx535_fs_key key = {0};
        key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
        key.sampler[0].result = SGX535_FS_RESULT_U8X4;
        key.sampler[0].linear = key.sampler[0].stride_mip_linear = 1;
        key.sampler[0].stride_spatial_linear = 1;
        key.sampler[0].stride_levels = 6;
        key.sampler[0].wrap[0] = key.sampler[0].wrap[1] = wraps[w];
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                       y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                       l = add(b, I(.op = SGX535_FS_UNIFORM)),
                       tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .comp = SGX535_FS_TEX_LOD,
                                      .src = {x, y, l}));
        texel_outputs(b, tex);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK);
        memcpy(code, p.words, p.instruction_count * 8u);
        code[p.instruction_count * 2u] = 0;
        code[p.instruction_count * 2u + 1u] = 0xf8040140u;
        for (unsigned n = 0; n < sizeof(lods) / sizeof(lods[0]); n++) {
            memset(&sim, 0, sizeof(sim));
            sim.sample = trilinear_chain_sample;
            const float lod = fminf(5.0f, fmaxf(0.0f, lods[n]));
            const unsigned a = (unsigned)floorf(lod), z = a < 5 ? a + 1u : a;
            const float fraction = lod - floorf(lod);
            for (unsigned k = 1; k < p.constant_count; k++) {
                const struct sgx535_fs_constant *c = &p.constant[k];
                if (c->kind == SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL)
                    sim.sa[k] = 0x7e000000u | (c->value >> 4 & 15u) << 4;
                else if (c->kind == SGX535_FS_CONSTANT_LEVEL_SIZE) {
                    const unsigned level = c->value >> 1 & 127u;
                    unsigned extent = (c->value & 1u ? 17u : 33u) >> level;
                    sim.sa[k] = sgx535_sim_bits((float)(extent ? extent : 1u));
                } else if (c->kind == SGX535_FS_CONSTANT_UNIFORM)
                    sim.sa[k] = sgx535_sim_bits(lods[n]);
                else if (c->kind == SGX535_FS_CONSTANT_LOD)
                    sim.sa[k] = sgx535_sim_bits((c->value & 3u) == 2   ? 1000.0f
                                                : (c->value & 3u) == 3 ? 15.0f
                                                                       : 0.0f);
                else if (c->kind == SGX535_FS_CONSTANT_BORDER) {
                    const float border[] = {.25f, .5f, .75f, 1.0f};
                    sim.sa[k] = sgx535_sim_bits(border[c->value & 3u]);
                } else
                    sim.sa[k] = c->value;
            }
            for (unsigned q = 0; q < 4; q++) {
                sim.pixel[q].pa[p.iteration[0].pa] =
                    sgx535_sim_bits(-.03f + (float)(q & 1u) * .01f);
                sim.pixel[q].pa[p.iteration[0].pa + 1u] =
                    sgx535_sim_bits(.97f + (float)(q >> 1) * .01f);
            }
            CHECK(sgx535_sim_run(&sim, code, p.instruction_count + 1u));
            for (unsigned q = 0; q < 4; q++) {
                float low[4], high[4];
                const float u = -.03f + (float)(q & 1u) * .01f, v = .97f + (float)(q >> 1) * .01f;
                trilinear_level_reference(a, u, v, wraps[w], low);
                trilinear_level_reference(z, u, v, wraps[w], high);
                for (unsigned c = 0; c < 4; c++) {
                    const float want = low[c] + fraction * (high[c] - low[c]);
                    CHECK(fabsf(sgx535_sim_f32(sim.pixel[q].r[p.color[c].number]) - want) < .002f);
                }
            }
        }
    }
    free(b);
}

/* A read at an explicit level that chooses its texture words, beside an implicit read at a computed
 * coordinate that key alpha_dead or zero_uniforms leaves without a use. Without the dead read only
 * the chain's own asks for the invalid pixels: with stale registers there the valid one's colour
 * stays. */
static void dead_read_beside_chain(void)
{
    static const float lods[] = {0, 1.5f, 5};
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program p;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned zero = 0; zero < 2; zero++) {
        struct sgx535_fs_key key = {0};
        uint16_t c[4], sum;
        key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
        key.sampler[0].linear = key.sampler[0].stride_mip_linear = 1;
        key.sampler[0].stride_levels = 6;
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                       y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                       l = add(b, I(.op = SGX535_FS_UNIFORM)),
                       none = add(b, I(.op = SGX535_FS_UNIFORM, .index = 1)),
                       dead = add(b, I(.op = SGX535_FS_TEX, .index = 1, .dim = 2,
                                       .src = {op2(b, SGX535_FS_MUL, x, l), y})),
                       tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .comp = SGX535_FS_TEX_LOD,
                                      .src = {x, y, l}));
        for (unsigned k = 0; k < 4; k++)
            c[k] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex}));
        sum = zero ? c[0] : constf(b, 0.0f);
        for (unsigned k = 0; k < 4; k++)
            sum =
                add(b, I(.op = SGX535_FS_MAD,
                         .src = {add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {dead})),
                                 zero ? none : constf(b, 0.25f), sum}));
        outputs(b, zero ? sum : c[0], c[1], c[2], zero ? c[3] : sum);
        key.zero_uniforms = (uint16_t)zero, key.alpha_dead = !zero;
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK &&
              printed(&p, "smp2d", NULL, NULL) == 2);
        memcpy(code, p.words, p.instruction_count * 8u);
        code[p.instruction_count * 2u] = 0;
        code[p.instruction_count * 2u + 1u] = 0xf8040140u;
        for (unsigned n = 0; n < sizeof(lods) / sizeof(lods[0]); n++) {
            uint32_t whole[3] = {0};
            for (unsigned stale = 0; stale < 2; stale++) {
                static struct sgx535_sim sim;
                memset(&sim, 0, sizeof(sim));
                sim.sample = trilinear_chain_sample;
                for (unsigned k = 1; k < p.constant_count; k++) {
                    const struct sgx535_fs_constant *w = &p.constant[k];
                    sim.sa[k] = w->kind == SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL
                                    ? 0x7e000000u | (w->value >> 4 & 15u) << 4
                                : w->kind == SGX535_FS_CONSTANT_UNIFORM
                                    ? sgx535_sim_bits(w->value ? 0.0f : lods[n])
                                : w->kind == SGX535_FS_CONSTANT_LOD
                                    ? sgx535_sim_bits((w->value & 3u) == 2   ? 1000.0f
                                                      : (w->value & 3u) == 3 ? 15.0f
                                                                             : 0.0f)
                                    : w->value;
                }
                for (unsigned q = 0; q < 4; q++) {
                    sim.invalid[q] = stale && q;
                    memset(sim.pixel[q].r, stale ? 0xff : 0, sizeof(sim.pixel[q].r));
                    for (unsigned k = 0; k < 2; k++)
                        sim.pixel[q].pa[p.iteration[0].pa + k] =
                            sgx535_sim_bits(.3f + .01f * (float)(q + k));
                }
                CHECK(sgx535_sim_run(&sim, code, p.instruction_count + 1u));
                for (unsigned k = 0; k < 3; k++) {
                    const uint32_t got = sim.pixel[0].r[p.color[k].number];
                    CHECK(p.color[k].bank == SGX535_USE_R && (!stale || got == whole[k]));
                    whole[k] = got;
                }
                CHECK(sgx535_sim_f32(whole[1]) > 0.0f);
            }
        }
    }
    free(b);
}

/* A stride chain's level chosen in the USE: nine levels' reads, gradients first, a wait after
 * each, the level GL's rule names on every side of a threshold. */
static void stride_levels_in_use(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {0};
    static struct sgx535_fs_program program;
    static uint32_t code[2u * (SGX535_FS_MAX_WORDS / 2u + 1u)];
    /* rho in texels; rho squared either side of 2 * 4^(k - 1) */
    static const struct {
        float rho;
        unsigned level;
    } cases[] = {{0.25f, 0}, {1, 0},     {1.39f, 0},  {1.43f, 1},  {2, 1},
                 {2.8f, 1},  {2.9f, 2},  {5.6f, 2},   {5.7f, 3},   {11.2f, 3},
                 {11.4f, 4}, {22.5f, 4}, {22.8f, 5},  {45.0f, 5},  {45.5f, 6},
                 {90.0f, 6}, {91.0f, 7}, {181.0f, 7}, {182.0f, 8}, {1000.0f, 8}};
    CHECK(b != NULL);
    if (!b)
        return;
    key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
    key.sampler[0].stride_levels = 9;
    for (unsigned form = 0; form < 3; form++) {
        const bool srgb = form == 1, wrapped = form == 2;
        unsigned reads = 0, gradients = 0, words = 0, tests = 0;
        uint16_t x, y, tex;
        key.sampler[0].result = srgb ? SGX535_FS_RESULT_U16X4 : SGX535_FS_RESULT_U8X4;
        key.sampler[0].storage = srgb ? SGX535_FS_RESULT_U8X4 : 0;
        key.sampler[0].decode = srgb ? SGX535_FS_DECODE_ALWAYS : 0;
        key.sampler[0].wrap[0] = key.sampler[0].wrap[1] =
            wrapped ? SGX535_FS_WRAP_REPEAT : SGX535_FS_WRAP_HW;
        b->n = 0;
        x = add(b, I(.op = SGX535_FS_INPUT));
        y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
        tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {x, y}));
        texel_outputs(b, tex);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &program) == SGX535_FS_OK);
        memcpy(code, program.words, 8u * program.instruction_count);
        code[2u * program.instruction_count] = 0;
        code[2u * program.instruction_count + 1u] = 0xf8040140u;
        for (uint32_t c = 1; c < program.constant_count; c++) {
            words += program.constant[c].kind == SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL;
            CHECK(program.constant[c].kind != SGX535_FS_CONSTANT_TEXTURE &&
                  program.constant[c].kind != SGX535_FS_CONSTANT_TEXTURE_DECODE);
        }
        CHECK(words == 27 && program.uses_derivatives);
        for (uint32_t k = 0; k < program.instruction_count; k++) {
            char text[128], next[128] = "";
            CHECK(sgx535_sim_text(program.words[2u * k], program.words[2u * k + 1u], text,
                                  sizeof(text)));
            if (k + 1u < program.instruction_count)
                CHECK(sgx535_sim_text(program.words[2u * k + 2u], program.words[2u * k + 3u], next,
                                      sizeof(next)));
            if (strncmp(text, "wdf", 3))
                CHECK(!strstr(text, "skipinv") == (k < quad_end(&program)));
            if (!strncmp(text, "fdsx", 4) || !strncmp(text, "fdsy", 4)) {
                gradients++;
                CHECK(!reads);
            }
            tests += strstr(text, ".test") != NULL;
            if (strstr(text, "smp2d")) {
                reads++;
                CHECK(!strstr(text, "replace") && !strncmp(next, "wdf", 3));
            }
        }
        CHECK(reads == 9 && gradients == 4 &&
              tests == (srgb ? 11u : 8u)); /* one decode per colour */
        /* the note's hand count within 20 %; the same limits */
        CHECK(program.temps <= 14 &&
              program.instruction_count <= (srgb      ? 96u
                                            : wrapped ? 84u
                                                      : 72u) &&
              program.constant_count <= 51);
        printf("stride levels form %u: %u instructions, %u temps, %u SA\n", form,
               (unsigned)program.instruction_count, (unsigned)program.temps,
               (unsigned)program.constant_count);
        for (unsigned t = 0; t < sizeof(cases) / sizeof(cases[0]); t++)
            chain_quad(&program, code, cases[t].rho, cases[t].level, srgb, wrapped);
    }
    /* inside flow, a bias or an explicit LOD keeps a refusal by name */
    key.sampler[0].wrap[0] = key.sampler[0].wrap[1] = 0;
    key.sampler[0].result = SGX535_FS_RESULT_U8X4;
    key.sampler[0].storage = key.sampler[0].decode = 0;
    b->n = 0;
    {
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                       y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                       lod = add(b, I(.op = SGX535_FS_CONST, .imm = 0x3f800000u)),
                       tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .comp = SGX535_FS_TEX_LOD,
                                      .src = {x, y, lod}));
        const uint16_t c = add(b, I(.op = SGX535_FS_TEXC, .comp = 0, .src = {tex}));
        outputs(b, c, c, c, c);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &program) == SGX535_FS_ERR_UNSUPPORTED);
    }
    free(b);
}
/* lod_select: sampler 0 the implicit read (one colour per test), sampler 1
 * level 0's texels, a column pattern along U. */
static const unsigned lod_min_texel[4] = {40, 200, 90, 77},
                      lod_mag_texel[2][4] = {{16, 128, 255, 64}, {200, 4, 96, 128}};
static uint32_t lod_texel(void *data, unsigned sampler, unsigned plane, const float c[3],
                          unsigned dim)
{
    const float *width = data;
    const unsigned *t = lod_min_texel;
    (void)plane, (void)dim;
    if (sampler == 1)
        t = lod_mag_texel[(unsigned)floorf(c[0] * *width) & 1u];
    return (uint32_t)t[3] << 24 | (uint32_t)t[0] << 16 | (uint32_t)t[1] << 8 | t[2];
}
/* The word in SA for constant K: which unit reads, by kind, and level 0's size. */
static void lod_constants(struct sgx535_sim *sim, const struct sgx535_fs_program *lod, float w,
                          float h)
{
    for (uint32_t c = 1; c < lod->constant_count; c++) {
        const struct sgx535_fs_constant *k = &lod->constant[c];
        sim->sa[c] = k->kind == SGX535_FS_CONSTANT_TEXTURE_DECODE   ? 0x7e000000u
                     : k->kind == SGX535_FS_CONSTANT_TEXTURE_LEVEL0 ? 0x7e000000u | 1u << 4
                     : k->kind == SGX535_FS_CONSTANT_TEXSIZE
                         ? sgx535_sim_bits(k->value & 3u ? h : w)
                         : k->value;
    }
}
/* One quad from U0, V0 with the steps in x and y, in texels of a W x H level 0;
 * MAG: the magnifying read must win on every pixel, else the implicit one. */
static void lod_quad(const struct sgx535_fs_program *lod, const uint32_t *code, float w, float h,
                     const float step[4], bool mag)
{
    static struct sgx535_sim sim;
    const float u0 = 3.5f / w, v0 = 2.5f / h;
    memset(&sim, 0, sizeof(sim));
    sim.sample = lod_texel, sim.sample_data = &w;
    lod_constants(&sim, lod, w, h);
    for (unsigned p = 0; p < 4; p++) {
        const float px = (float)(p & 1u), py = (float)(p >> 1);
        const float u = u0 + (px * step[0] + py * step[2]) / w;
        const float v = v0 + (px * step[1] + py * step[3]) / h;
        sim.pixel[p].pa[lod->iteration[0].pa] = sgx535_sim_bits(u);
        sim.pixel[p].pa[lod->iteration[0].pa + 1u] = sgx535_sim_bits(v);
    }
    CHECK(sgx535_sim_run(&sim, code, lod->instruction_count + 1u));
    for (unsigned p = 0; p < 4; p++)
        for (unsigned c = 0; c < 4; c++) {
            const float got = sgx535_sim_f32(sim.pixel[p].r[lod->color[c].number]);
            const float x = 3.5f + (float)(p & 1u) * step[0] + (float)(p >> 1) * step[2] - 0.5f;
            const float f = x - floorf(x);
            const unsigned left = (unsigned)floorf(x) & 1u;
            const float a = c < 3 ? srgb_linear(lod_mag_texel[left][c])
                                  : (float)lod_mag_texel[left][c] / 255.0f,
                        b = c < 3 ? srgb_linear(lod_mag_texel[!left][c])
                                  : (float)lod_mag_texel[!left][c] / 255.0f;
            const float min =
                c < 3 ? srgb_linear(lod_min_texel[c]) : (float)lod_min_texel[c] / 255.0f;
            CHECK(fabsf(got - (mag ? a + (b - a) * f : min)) < 1.0f / 512.0f);
        }
}
static void lod_select_in_use(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {0};
    static struct sgx535_fs_program lod, plain;
    static uint32_t code[2u * (SGX535_FS_MAX_WORDS / 2u + 1u)];
    /* steps (dudx, dvdx, dudy, dvdy) in texels; no exact tie on r = 2 */
    static const struct {
        float step[4];
        bool mag;
    } cases[] = {
        {{1, 0, 0, 1}, true},                                        /* 1:1 */
        {{0.25f, 0, 0, 0.25f}, true},                                /* 4x */
        {{1.39f, 0, 0, 1.39f}, true},                                /* r 1.93 */
        {{1.43f, 0, 0, 1.43f}, false},                               /* r 2.04 */
        {{2, 0, 0, 2}, false},                                       /* 2:1 */
        {{8, 0, 0, 8}, false},         {{0.99f, 0.99f, 0, 0}, true}, /* the sum in x, r 1.96 */
        {{1.01f, 1.01f, 0, 0}, false},                               /* r 2.04 */
        {{0, 0, 1.01f, 1.01f}, false},                               /* the same in y */
        {{0, 0, 0.99f, 0.99f}, true},
    };
    uint16_t x, y, tex;
    CHECK(b != NULL);
    if (!b)
        return;
    key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
    key.sampler[0].result = SGX535_FS_RESULT_U16X4;
    key.sampler[0].storage = SGX535_FS_RESULT_U8X4;
    key.sampler[0].decode = SGX535_FS_DECODE_ALWAYS;
    key.sampler[0].decode_linear = 1;
    key.sampler[0].lod_select = 1;
    for (unsigned computed = 0; computed < 2; computed++) {
        unsigned sa[2] = {0}, reads = 0, gradients = 0, first_read = 0;
        b->n = 0;
        x = add(b, I(.op = SGX535_FS_INPUT));
        y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
        /* A division by a varying q of 1 is GL's fixed function read. */
        tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2,
                       .src = {computed ? op2(b, SGX535_FS_MUL, x,
                                              add(b, I(.op = SGX535_FS_CONST, .imm = 0x3f800000u)))
                                        : x,
                               y}));
        texel_outputs(b, tex);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &lod) == SGX535_FS_OK);
        memcpy(code, lod.words, 8u * lod.instruction_count);
        code[2u * lod.instruction_count] = 0;
        code[2u * lod.instruction_count + 1u] = 0xf8040140u;
        for (uint32_t c = 1; c < lod.constant_count; c++) {
            sa[0] += lod.constant[c].kind == SGX535_FS_CONSTANT_TEXTURE_DECODE;
            sa[1] += lod.constant[c].kind == SGX535_FS_CONSTANT_TEXTURE_LEVEL0;
            CHECK(lod.constant[c].kind != SGX535_FS_CONSTANT_TEXTURE);
        }
        CHECK(sa[0] == 3 && sa[1] == 3 && lod.uses_derivatives);
        /* no limit raised: the note's hand count holds within 20 % */
        CHECK(lod.temps <= 33 && lod.instruction_count <= 246 && lod.constant_count <= 21);
        for (uint32_t k = 0; k < lod.instruction_count; k++) {
            char text[128];
            CHECK(sgx535_sim_text(lod.words[2u * k], lod.words[2u * k + 1u], text, sizeof(text)));
            /* nothing may skip the lanes the gradients and implicit read see */
            if (strncmp(text, "wdf", 3))
                CHECK(!strstr(text, "skipinv") == (k < quad_end(&lod)));
            if (!strncmp(text, "fdsx", 4) || !strncmp(text, "fdsy", 4)) {
                gradients++;
                CHECK(!reads);
            }
            if (strstr(text, "smp2d")) {
                if (!reads++)
                    first_read = k;
                /* the implicit read first, then four taps of replaced LOD 0 */
                CHECK(!strstr(text, "replace") == (reads == 1));
            }
            /* a read's result is never read before its wait */
            CHECK(!reads || k != first_read + 1u || !strncmp(text, "wdf", 3));
        }
        CHECK(reads == 5 && gradients == 4);
        for (unsigned t = 0; t < sizeof(cases) / sizeof(cases[0]); t++) {
            lod_quad(&lod, code, 256.0f, 256.0f, cases[t].step, cases[t].mag);
            lod_quad(&lod, code, 64.0f, 16.0f, cases[t].step, cases[t].mag);
        }
    }
    /* Every other form still refuses by name. */
    key.sampler[0].wrap[0] = SGX535_FS_WRAP_REPEAT;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &plain) == SGX535_FS_ERR_UNSUPPORTED);
    key.sampler[0].wrap[0] = 0;
    key.sampler[0].decode = SGX535_FS_DECODE_NONE;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &plain) != SGX535_FS_OK);
    free(b);
}

/* The epilogue's first pack writes pa0's G and R bytes from pa1 and pa0
 * (fs_epilogue.c pack, COLOR0 in the varying's PA): R must be the varying's
 * own value, read before the instruction writes its destination, as every
 * other instruction of the model stages its results. GL's blend reads the
 * fragment's R (GL ES 2.0 4.1.6): 0.84375 is R = 215; the varying's float
 * with G's byte 0x68 written into it first gives 216. */
static void pack_reads_sources_first(void)
{
    uint32_t code[4], count = 0;
    struct sgx535_sim sim;
    const struct sgx535_use_operand pa0 = {SGX535_USE_PA, 0, 0}, pa1 = {SGX535_USE_PA, 1, 0};
    const struct sgx535_use_instruction pack = {.opcode = SGX535_USE_PCKU8F32,
                                                .skipinv = 1,
                                                .end = 1,
                                                .scale = 1,
                                                .writemask = 1,
                                                .mask = 6,
                                                .dst = pa0,
                                                .src = {{SGX535_USE_R, 0, 0}, pa1, pa0}};
    CHECK(sgx535_use_append(code, &count, 2, &pack) == SGX535_USE_OK && count == 1);
    memset(&sim, 0, sizeof(sim));
    for (unsigned p = 0; p < 4; p++) {
        sim.pixel[p].pa[0] = sgx535_sim_bits(0.84375f);
        sim.pixel[p].pa[1] = sgx535_sim_bits(0.40625f);
    }
    CHECK(sgx535_sim_run(&sim, code, count));
    for (unsigned p = 0; p < 4; p++)
        CHECK((sim.pixel[p].pa[0] >> 8 & 0xffffu) == (215u << 8 | 104u));
}

/* The second pack and DEPTHF run after the first pack wrote pa0's G and R
 * bytes: COLOR0's B and A, or gl_FragDepth, taken unmodified from the first
 * varying (pa0) must still read it whole, in a masked write (0), behind an
 * alpha test (1) and with depth (2). */
static void pack_keeps_pa0_sources(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned form = 0; form < 3; form++) {
        const struct sgx535_fs_epilogue_key k = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                 .colormask = form ? 15 : 7,
                                                 .alpha_test = form == 1};
        static const float uniform[4] = {0.25f, 0.75f, 1.0f, 0.0f};
        struct inputs in;
        struct sgx535_sim sim;
        uint16_t u[4];
        b->n = 0;
        uint16_t x = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
        for (unsigned c = 0; c < 4; c++)
            u[c] = add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)c));
        if (form == 2) {
            outputs(b, u[0], u[1], u[2], u[3]);
            add(b, I(.op = SGX535_FS_OUTPUT, .index = SGX535_FS_DEPTH, .src = {x}));
        } else
            outputs(b, u[0], u[1], x, x);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        CHECK(form == 2 ? body.depth.bank == SGX535_USE_PA && !body.depth.number
                        : body.color[2].bank == SGX535_USE_PA && !body.color[2].number);
        CHECK(sgx535_fs_link(&body, &k, &variant) == SGX535_FS_OK);
        memset(&in, 0, sizeof(in));
        for (unsigned p = 0; p < 4; p++)
            in.varying[p][0][0] = 0.5f;
        for (unsigned c = 0; c < 4; c++)
            in.uniform[c] = sgx535_sim_bits(uniform[c]);
        load(&sim, &key, &in);
        bool ran = sgx535_sim_run(&sim, variant.words,
                                  variant.phase2 ? variant.phase2 : variant.instruction_count) &&
                   (!variant.phase2 || sgx535_sim_run(&sim, variant.words + 2u * variant.phase2,
                                                      variant.instruction_count - variant.phase2));
        CHECK(ran);
        for (unsigned p = 0; ran && p < 4; p++) {
            /* B, G, R, A; a masked-out A keeps the target's zero */
            const float want[4] = {form == 2 ? 1.0f : 0.5f, 0.75f, 0.25f,
                                   form == 2 ? 0.0f
                                   : form    ? 0.5f
                                             : -1.0f};
            for (unsigned c = 0; c < 4; c++) {
                const int got = (int)(sim.pixel[p].o[0] >> (8u * c) & 0xffu),
                          w = want[c] < 0 ? 0 : (int)(want[c] * 255.0f + 0.5f);
                if (got - w < -1 || got - w > 1)
                    fprintf(stderr, "pa0 pack form %u pixel %u byte %u: %d, want %d\n", form, p, c,
                            got, w);
                CHECK(got - w >= -1 && got - w <= 1);
            }
            if (form == 2)
                CHECK(sim.pixel[p].depth == 0.5f);
        }
    }
    free(b);
}

/* A loop whose condition never ends it (uniform, per-pixel, and a uniform
 * loop in another) leaves at the program's 65,537th round: the rounds of all
 * its loops count together, so the body runs 65,536 times (65,535 in the
 * inner loop) and the program ends; nesting cannot multiply them. */
static void bounded_loops(void)
{
    static const struct sgx535_fs_epilogue_key opaque = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                         .colormask = 15};
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned form = 0; form < 3; form++) {
        struct inputs in;
        struct sgx535_sim sim;
        b->n = 0;
        uint16_t zero = constf(b, 0), one = constf(b, 1);
        add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {zero}));
        add(b, I(.op = SGX535_FS_LOOP, .imm = form == 1));
        if (form == 2)
            add(b, I(.op = SGX535_FS_LOOP));
        uint16_t count = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
        add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_ADD, count, one)}));
        add(b, I(.op = SGX535_FS_ENDLOOP));
        if (form == 2)
            add(b, I(.op = SGX535_FS_ENDLOOP));
        count = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
        /* the expected rounds: 0.5; one fewer 0, one more 1 */
        uint16_t r =
            add(b, I(.op = SGX535_FS_MAD, .src = {count, constf(b, 0.5f),
                                                  constf(b, form == 2 ? -32767.0f : -32767.5f)}));
        outputs(b, r, zero, zero, one);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        CHECK(!!body.per_instance == (form == 1));
        CHECK(sgx535_fs_link(&body, &opaque, &variant) == SGX535_FS_OK);
        memset(&in, 0, sizeof(in));
        load(&sim, &key, &in);
        sim.max_steps = 4000000u;
        bool ran = sgx535_sim_run(&sim, variant.words, variant.instruction_count);
        if (!ran)
            fprintf(stderr, "bounded loop %u: model: %s\n", form, sim.error);
        CHECK(ran);
        for (unsigned p = 0; ran && p < 4; p++) {
            int red = (int)(sim.pixel[p].o[0] >> 16 & 0xffu);
            if (red < 127 || red > 128)
                fprintf(stderr, "bounded loop %u pixel %u: %08x\n", form, p, sim.pixel[p].o[0]);
            CHECK(red >= 127 && red <= 128);
        }
    }
    free(b);
}

/* The draw's loop cap (sgx535_loop_budget.h): its values at the design's
 * points and ends, the one SA word a loop program reads with the count of
 * the instructions inside its loop, and the model's rounds stopping at the
 * word given. */
static void loop_budget(void)
{
    static const struct sgx535_fs_epilogue_key opaque = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                         .colormask = 15};
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    struct inputs in;
    struct sgx535_sim sim;
    unsigned caps = 0, at = 0;
    CHECK(sgx535_loop_cap(1024u * 768u, 20u) == 22u);
    CHECK(sgx535_loop_cap(160u * 160u, 20u) == 699u);
    CHECK(sgx535_loop_cap(250u * 250u, 15u) == 382u); /* glsl-fs-loop-300's 300 rounds fit */
    CHECK(sgx535_loop_cap(4u, 20u) == 65536u && sgx535_loop_cap(0u, 20u) == 65536u);
    /* N_occ: a 2 x 2 draw of a 1,415-instruction loop counts 16 instances, 15,828 rounds (63,312
     * at 4) */
    CHECK(sgx535_loop_cap(4u, 1415u) == 15828u && sgx535_loop_cap(1u, 1415u) == 15828u &&
          sgx535_loop_cap(SGX535_LOOP_N_OCC, 1415u) == 15828u &&
          sgx535_loop_cap(SGX535_LOOP_N_OCC + 1u, 1415u) == 14897u);
    /* SGX535_LOOP_SURE_READS: the least cap of a round with as many reads, in the largest program,
     * each of whose instructions waits for local memory (the 4), in a polygon pair's bands of two
     * rows of 2048 pixels, which count twice, beside vertex loops */
    for (uint64_t pixels = 2u * 2u * 2048u; pixels <= 2u * 2048u * 2048u; pixels *= 2u)
        for (uint32_t k = 4u * SGX535_FS_MAX_WORDS / 2u; k; k /= 2u) {
            static const struct sgx535_loop_trips unknown;
            const struct sgx535_loop_draw l = sgx535_loop_draw(
                &unknown, NULL, 0, pixels, 2u * 2u * 2048u, SGX535_LOOP_PRICE_OCC,
                sgx535_loop_pixel_price(k, SGX535_LOOP_SURE_READS),
                sgx535_loop_pixel_cap(pixels, 2u * 2u * 2048u, SGX535_FS_MAX_WORDS / 2u, k),
                sgx535_loop_room(SGX535_LOOP_LEAST), true);
            CHECK(l.cap >= 1u);
        }
    CHECK(sgx535_loop_cap(UINT64_C(1) << 32, 1000u) ==
          0u); /* one round passes the budget: no body */
    CHECK(b != NULL);
    if (!b)
        return;
    uint16_t zero = constf(b, 0), one = constf(b, 1);
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {zero}));
    add(b, I(.op = SGX535_FS_LOOP)); /* no break: only the cap ends it */
    uint16_t count = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_ADD, count, one)}));
    add(b, I(.op = SGX535_FS_ENDLOOP));
    count = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
    outputs(b, op2(b, SGX535_FS_MUL, count, constf(b, 1.0f / 16.0f)), zero, zero, one);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    for (unsigned k = 1; k < body.constant_count; k++)
        if (body.constant[k].kind == SGX535_FS_CONSTANT_LOOP_CAP) {
            caps++, at = k;
            /* the loop only: its count, test, branches and the add */
            CHECK(body.constant[k].value > 3u && body.constant[k].value < body.instruction_count);
        }
    CHECK(caps == 1u);
    CHECK(sgx535_fs_link(&body, &opaque, &variant) == SGX535_FS_OK);
    memset(&in, 0, sizeof(in));
    load(&sim, &key, &in);
    sim.sa[at] = 0x40a00000u; /* a cap of 5: the body runs five rounds */
    CHECK(sgx535_sim_run(&sim, variant.words, variant.instruction_count));
    for (unsigned p = 0; p < 4; p++) {
        const int red = (int)(sim.pixel[p].o[0] >> 16 & 0xffu); /* 5 / 16 */
        CHECK(red >= 79 && red <= 80);
    }
    free(b);
}

/* The rounds of all a program's loops count together, and a loop top counts whether its condition
 * ends the loop or not (docs/internals/compiler/index.md#loop-budget): a cap of C lets the tops 1..C run their
 * bodies and ends every loop at the top that passes C. The model replays that count for two nested
 * counted loops, as piglit's glsl-fs-vec4-indexing-temp-dst-in-nested-loop-combined runs them
 * (cap 9 there: 583 loop instructions on a 250 x 250 target). */
static unsigned nested_bodies(unsigned a, unsigned b, unsigned cap)
{
    unsigned top = 0, bodies = 0;
    for (unsigned i = 0; ++top <= cap && i < a; i++)
        for (unsigned j = 0; ++top <= cap && j < b; j++)
            bodies++;
    return bodies;
}

static void nested_loop_cap(void)
{
    static const struct sgx535_fs_epilogue_key opaque = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                         .colormask = 15};
    static const unsigned counts[][2] = {{0, 0}, {1, 1}, {3, 1}, {1, 3}, {2, 3}, {2, 4},
                                         {2, 5}, {1, 6}, {4, 1}, {4, 2}, {3, 5}};
    static const unsigned caps[] = {1, 2, 5, 9, 12, 100};
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned c = 0; c < sizeof(counts) / sizeof(counts[0]); c++)
        for (unsigned k = 0; k < sizeof(caps) / sizeof(caps[0]); k++) {
            struct inputs in;
            struct sgx535_sim sim;
            unsigned at = 0, want = nested_bodies(counts[c][0], counts[c][1], caps[k]);
            b->n = 0;
            uint16_t zero = constf(b, 0), one = constf(b, 1);
            add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {zero})); /* outer count */
            add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {zero})); /* bodies run */
            add(b, I(.op = SGX535_FS_LOOP));
            uint16_t i = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
            add(b, I(.op = SGX535_FS_IF,
                     .src = {op2(b, SGX535_FS_SGE, i, constf(b, (float)counts[c][0]))}));
            add(b, I(.op = SGX535_FS_BREAK));
            add(b, I(.op = SGX535_FS_ENDIF));
            add(b, I(.op = SGX535_FS_STORE, .index = 2, .src = {zero})); /* inner count */
            add(b, I(.op = SGX535_FS_LOOP));
            uint16_t j = add(b, I(.op = SGX535_FS_LOAD, .index = 2));
            add(b, I(.op = SGX535_FS_IF,
                     .src = {op2(b, SGX535_FS_SGE, j, constf(b, (float)counts[c][1]))}));
            add(b, I(.op = SGX535_FS_BREAK));
            add(b, I(.op = SGX535_FS_ENDIF));
            add(b, I(.op = SGX535_FS_STORE, .index = 2, .src = {op2(b, SGX535_FS_ADD, j, one)}));
            uint16_t n = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
            add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {op2(b, SGX535_FS_ADD, n, one)}));
            add(b, I(.op = SGX535_FS_ENDLOOP));
            add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {op2(b, SGX535_FS_ADD, i, one)}));
            add(b, I(.op = SGX535_FS_ENDLOOP));
            n = add(b, I(.op = SGX535_FS_LOAD, .index = 1));
            outputs(b, op2(b, SGX535_FS_MUL, n, constf(b, 1.0f / 32.0f)), zero, zero, one);
            CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
            for (unsigned x = 1; x < body.constant_count; x++)
                if (body.constant[x].kind == SGX535_FS_CONSTANT_LOOP_CAP)
                    at = x;
            CHECK(at != 0u);
            CHECK(sgx535_fs_link(&body, &opaque, &variant) == SGX535_FS_OK);
            memset(&in, 0, sizeof(in));
            load(&sim, &key, &in);
            {
                const float cap = (float)caps[k];
                memcpy(&sim.sa[at], &cap, sizeof(cap));
            }
            CHECK(sgx535_sim_run(&sim, variant.words, variant.instruction_count));
            for (unsigned p = 0; p < 4; p++) {
                const unsigned got = ((sim.pixel[p].o[0] >> 16 & 0xffu) * 32u + 127u) / 255u;
                if (got != want)
                    fprintf(stderr, "nested loops %u x %u cap %u pixel %u: %u bodies, want %u\n",
                            counts[c][0], counts[c][1], caps[k], p, got, want);
                CHECK(got == want);
            }
        }
    free(b);
}

/* SOPWM's ASAT selector is SRC_ALPHA_SATURATE: min(As, 1 - Ad) on the colour bytes and
 * one on the alpha byte (Dell and LOOX). */
static void sopwm_asat_alpha_one(void)
{
    uint32_t code[4], count = 0;
    struct sgx535_sim sim;
    const struct sgx535_use_instruction blend = {
        .opcode = SGX535_USE_SOPWM,
        .end = 1,
        .mask = 15,
        .dst = {SGX535_USE_R, 0, 0},
        .src = {{SGX535_USE_R, 0, 0}, {SGX535_USE_R, 2, 0}, {SGX535_USE_R, 3, 0}},
        .csel1 = 0,
        .csel2 = 1};
    CHECK(sgx535_use_append(code, &count, 2, &blend) == SGX535_USE_OK && count == 1);
    memset(&sim, 0, sizeof(sim));
    for (unsigned p = 0; p < 4; p++) {
        sim.pixel[p].r[2] = 0x40102030u; /* As 0x40 */
        sim.pixel[p].r[3] = 0xc7806040u; /* Ad 0xc7 */
    }
    CHECK(sgx535_sim_run(&sim, code, count));
    /* alpha: zero x s's alpha + d's 0xc7 x one (min(As, 1 - Ad) would give 0x2c) */
    for (unsigned p = 0; p < 4; p++)
        CHECK(sim.pixel[p].r[0] >> 24 == 0xc7u);
}

/* F32 edges as the GMA 500 and the GMA 600 compute them:
 * NaN results are 0x7fffffff, denormal operands and results are zeros of their sign,
 * MIN/MAX yield the non-NaN operand (two NaNs: src2), -0 orders below +0. FFRC's fraction of a
 * number just below 0 is neither the nearest F32 nor the exact one cut off. */
static void f32_edges(void)
{
    static const struct {
        uint8_t opcode;
        uint32_t a, b, want;
    } row[] = {
        {SGX535_USE_FRSQ, 0xbf800000u, 0, 0x7fffffffu},           /* rsq(-1) */
        {SGX535_USE_FRCP, 0x7fbfffffu, 0, 0x7fffffffu},           /* rcp(sNaN) */
        {SGX535_USE_FRCP, 0x7f000000u, 0, 0x00000000u},           /* 1/2^127: denormal result */
        {SGX535_USE_FLOG, 0x80400000u, 0, 0xff800000u},           /* log2(-denormal) = log2(-0) */
        {SGX535_USE_FMIN, 0x80400000u, 0x3f800000u, 0x80000000u}, /* -denormal reads -0 */
        {SGX535_USE_FMIN, 0x7fc00000u, 0x40000000u, 0x40000000u},
        {SGX535_USE_FMAX, 0x7fbfffffu, 0xffc00000u, 0xffc00000u}, /* two NaNs: src2 */
        {SGX535_USE_FMIN, 0x00000000u, 0x80000000u, 0x80000000u},
        {SGX535_USE_FMAX, 0x80000000u, 0x00000000u, 0x00000000u},
        {SGX535_USE_FFRC, 0xbeffffffu, 0xbeffffffu, 0x3f000001u}, /* fract(x): the nearest is one */
        {SGX535_USE_FFRC, 0xbd7ffffeu, 0xbd7ffffeu, 0x3f700001u}, /* place lower */
        {SGX535_USE_FFRC, 0xbad9999au, 0xbad9999au, 0x3f7f9334u},
        {SGX535_USE_FFRC, 0xb57fffffu, 0xb57fffffu, 0x3f7ffff1u},
        {SGX535_USE_FFRC, 0xb3000002u, 0xb3000002u, 0x3f800000u}, /* 1 itself */
        {SGX535_USE_FFRC, 0x40200000u, 0x40200000u, 0x3f000000u}, /* 2.5 */
        {SGX535_USE_FFRC, 0x80000000u, 0xb3000002u, 0x3f800000u}, /* -0 - floor(x) */
    };
    for (unsigned i = 0; i < sizeof(row) / sizeof(row[0]); i++) {
        uint32_t code[4], count = 0;
        struct sgx535_sim sim;
        const bool two = row[i].opcode == SGX535_USE_FMIN || row[i].opcode == SGX535_USE_FMAX ||
                         row[i].opcode == SGX535_USE_FFRC;
        const struct sgx535_use_instruction in = {
            .opcode = row[i].opcode,
            .end = 1,
            .dst = {SGX535_USE_R, 1, 0},
            .src = {{SGX535_USE_R, 0, 0}, {SGX535_USE_R, 2, 0}, {SGX535_USE_R, two ? 3u : 0u, 0}}};
        CHECK(sgx535_use_append(code, &count, 2, &in) == SGX535_USE_OK && count == 1);
        memset(&sim, 0, sizeof(sim));
        for (unsigned p = 0; p < 4; p++)
            sim.pixel[p].r[2] = row[i].a, sim.pixel[p].r[3] = row[i].b;
        CHECK(sgx535_sim_run(&sim, code, count) && sim.pixel[0].r[1] == row[i].want);
    }
}

/* PCKU8F32 rounds the exact c x 255 to nearest: (k + 0.5)/255's nearest floats land on the
 * byte nearer the product, not on the F32 product's even neighbour (Dell and
 * LOOX ties). */
static void pack_rounds_exact_product(void)
{
    static const uint32_t in[4] = {0x3f3a3a3au, 0x3c909091u, 0x3f5f5f5fu, 0x3e26a6a7u};
    static const uint32_t want[4] = {185, 5, 222, 42};
    uint32_t code[4], count = 0;
    struct sgx535_sim sim;
    const struct sgx535_use_instruction pack = {
        .opcode = SGX535_USE_PCKU8F32,
        .end = 1,
        .scale = 1,
        .writemask = 1,
        .mask = 1,
        .dst = {SGX535_USE_R, 9, 0},
        .src = {{SGX535_USE_R, 0, 0}, {SGX535_USE_R, 2, 0}, {SGX535_USE_R, 3, 0}}};
    CHECK(sgx535_use_append(code, &count, 2, &pack) == SGX535_USE_OK && count == 1);
    memset(&sim, 0, sizeof(sim));
    for (unsigned p = 0; p < 4; p++)
        sim.pixel[p].r[2] = in[p];
    CHECK(sgx535_sim_run(&sim, code, count));
    for (unsigned p = 0; p < 4; p++)
        CHECK((sim.pixel[p].r[9] & 0xffu) == want[p]);
}

/* PCKU8F32 with all four bytes: src1 and src2 in turn from the lowest byte (Dell
 * and LOOX: 0.2 and 0.6 packed 0x99339933); 0011 and 1100 as before. */
static void pack_four_bytes_alternate(void)
{
    static const struct {
        uint8_t mask;
        uint32_t want;
    } row[] = {{15, 0x99339933u}, {3, 0x5a5a9933u}, {12, 0x99335a5au}};
    for (unsigned i = 0; i < sizeof(row) / sizeof(row[0]); i++) {
        uint32_t code[4], count = 0;
        struct sgx535_sim sim;
        const struct sgx535_use_instruction pack = {
            .opcode = SGX535_USE_PCKU8F32,
            .end = 1,
            .scale = 1,
            .mask = row[i].mask,
            .dst = {SGX535_USE_R, 9, 0},
            .src = {{SGX535_USE_R, 0, 0}, {SGX535_USE_R, 2, 0}, {SGX535_USE_R, 3, 0}}};
        CHECK(sgx535_use_append(code, &count, 2, &pack) == SGX535_USE_OK && count == 1);
        memset(&sim, 0, sizeof(sim));
        for (unsigned p = 0; p < 4; p++)
            sim.pixel[p].r[2] = 0x3e4ccccdu, sim.pixel[p].r[3] = 0x3f19999au,
            sim.pixel[p].r[9] = 0x5a5a5a5au;
        CHECK(sgx535_sim_run(&sim, code, count) && sim.pixel[0].r[9] == row[i].want);
    }
}

/* FDP: the sum over the repeat of src1[k] x src2[k] (the comparison compiler's IFDP_RPT),
 * written to the last iteration's destination (Dell and LOOX); the earlier
 * destinations keep their words. */
static void fdp_sums_the_repeat(void)
{
    static const uint32_t a[3] = {0x3f800000u, 0xc0000000u, 0x3f000000u}; /* 1, -2, 0.5 */
    static const uint32_t b[3] = {0x40400000u, 0x40800000u, 0xc1000000u}; /* 3, 4, -8 */
    uint32_t code[4], count = 0;
    struct sgx535_sim sim;
    const struct sgx535_use_instruction dp = {
        .opcode = SGX535_USE_FDP,
        .skipinv = 1,
        .repeat = 3,
        .end = 1,
        .dst = {SGX535_USE_R, 1, 0},
        .src = {{SGX535_USE_R, 0, 0}, {SGX535_USE_R, 4, 0}, {SGX535_USE_R, 8, 0}}};
    CHECK(sgx535_use_append(code, &count, 2, &dp) == SGX535_USE_OK && count == 1);
    memset(&sim, 0, sizeof(sim));
    for (unsigned p = 0; p < 4; p++) {
        sim.pixel[p].r[1] = sim.pixel[p].r[2] = 0x5a5a5a5au;
        for (unsigned k = 0; k < 3; k++)
            sim.pixel[p].r[4 + k] = a[k], sim.pixel[p].r[8 + k] = b[k];
    }
    CHECK(sgx535_sim_run(&sim, code, count));
    for (unsigned p = 0; p < 4; p++)
        CHECK(sim.pixel[p].r[3] == 0xc1100000u && sim.pixel[p].r[1] == 0x5a5a5a5au &&
              sim.pixel[p].r[2] == 0x5a5a5a5au); /* -9 */
}

/* TEST of a float ALU's NaN result: GT and GE false, NE true (an IEEE comparison with zero;
 * Dell and LOOX); a bitwise ALU's NaN-patterned word tests by its bits. */
static void test_nan_unordered(void)
{
    static const struct {
        uint8_t alu, test;
        uint32_t a, b;
        bool want;
    } row[] = {
        {SGX535_USE_ALU_FADD, SGX535_USE_TEST_GT, 0x7fbfffffu, 0x7fc00000u, false},
        {SGX535_USE_ALU_FADD, SGX535_USE_TEST_GE, 0xff800000u, 0x7fbfffffu, false},
        {SGX535_USE_ALU_FMAX, SGX535_USE_TEST_GT, 0x7fbfffffu, 0x7fc00000u, false},
        {SGX535_USE_ALU_FADD, SGX535_USE_TEST_NE, 0x7fbfffffu, 0x7fc00000u, true},
        {SGX535_USE_ALU_FADD, SGX535_USE_TEST_GT, 0x3f800000u, 0x3f800000u, true},
        {SGX535_USE_ALU_AND, SGX535_USE_TEST_GE, 0x7fffdfdfu, 0xffffffffu, true},
    };
    for (unsigned i = 0; i < sizeof(row) / sizeof(row[0]); i++) {
        uint32_t code[4], count = 0;
        struct sgx535_sim sim;
        const struct sgx535_use_instruction in = {
            .opcode = SGX535_USE_TEST,
            .alu = row[i].alu,
            .test = row[i].test,
            .pdst = 1,
            .src = {{SGX535_USE_R, 0, 0}, {SGX535_USE_R, 2, 0}, {SGX535_USE_R, 3, 0}}};
        const struct sgx535_use_instruction end = {.opcode = SGX535_USE_NOP, .end = 1};
        CHECK(sgx535_use_append(code, &count, 2, &in) == SGX535_USE_OK &&
              sgx535_use_append(code, &count, 2, &end) == SGX535_USE_OK);
        memset(&sim, 0, sizeof(sim));
        for (unsigned p = 0; p < 4; p++)
            sim.pixel[p].r[2] = row[i].a, sim.pixel[p].r[3] = row[i].b;
        CHECK(sgx535_sim_run(&sim, code, count) && sim.pixel[0].p[1] == row[i].want);
    }
}

/* One program of == and != on the model: R = (A != C), G = (A == C), or a discard where A != C.
 * Operands: shape 0 two varyings, 1 two uniforms, 2 a varying and the literal C. integral: the
 * compares are the adapter's of integers or Booleans (imm 1). mod: the modifiers of C. */
struct equal_case {
    unsigned shape;
    bool kill, integral;
    uint8_t mod;
};
static bool equal_pair(struct equal_case k, uint32_t a, uint32_t c, bool *unequal, bool *equal,
                       uint32_t *size)
{
    static const struct sgx535_fs_epilogue_key opaque = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                         .colormask = 15};
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    struct sgx535_sim sim;
    struct inputs in;
    bool ok = b != NULL;
    if (!ok)
        return false;
    memset(&in, 0, sizeof(in));
    for (unsigned p = 0; p < 4; p++)
        in.varying[p][0][0] = f32(a), in.varying[p][1][0] = f32(c);
    in.uniform[0] = a, in.uniform[1] = c;
    uint16_t x = k.shape == 1 ? add(b, I(.op = SGX535_FS_UNIFORM, .index = 0))
                              : add(b, I(.op = SGX535_FS_INPUT, .index = 0));
    uint16_t y = k.shape == 1   ? add(b, I(.op = SGX535_FS_UNIFORM, .index = 1))
                 : k.shape == 2 ? add(b, I(.op = SGX535_FS_CONST, .imm = c))
                                : add(b, I(.op = SGX535_FS_INPUT, .index = 1));
    uint16_t ne =
        add(b, I(.op = SGX535_FS_SNE, .imm = k.integral, .mod = {0, k.mod}, .src = {x, y}));
    uint16_t one = constf(b, 1.0f);
    if (k.kill) {
        add(b, I(.op = SGX535_FS_KILL, .src = {ne}));
        outputs(b, one, one, one, one);
    } else
        outputs(b, ne,
                add(b, I(.op = SGX535_FS_SEQ, .imm = k.integral, .mod = {0, k.mod}, .src = {x, y})),
                constf(b, 0.0f), one);
    ok = sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK &&
         sgx535_fs_link(&body, &opaque, &variant) == SGX535_FS_OK;
    free(b);
    if (!ok)
        return false;
    load(&sim, &key, &in);
    ok = sgx535_sim_run(&sim, variant.words,
                        variant.phase2 ? variant.phase2 : variant.instruction_count) &&
         (!variant.phase2 || sgx535_sim_run(&sim, variant.words + 2u * variant.phase2,
                                            variant.instruction_count - variant.phase2));
    *unequal = k.kill ? sim.pixel[0].discarded : (sim.pixel[0].o[0] >> 16 & 0xffu) == 255u;
    *equal = (sim.pixel[0].o[0] >> 8 & 0xffu) == 255u;
    *size = body.instruction_count;
    return ok;
}

/* a - b is NaN for inf - inf, which a TEST of the difference calls unequal. Two float operands
 * that may both be infinite compare max(|d|, 0) of d = a - b instead: MAX returns the non-NaN
 * operand, so inf equals inf and a NaN operand compares equal (as in the vertex stage;
 * docs/internals/compiler/index.md). A finite constant operand keeps the plain difference, whose NaN is then a
 * NaN operand and compares unequal, as in IEEE; so does a compare the adapter marks as of
 * integers or Booleans (imm 1), whose operands are never both infinite. */
static void equality_of_infinities(void)
{
#define INF 0x7f800000u
#define NEG_INF 0xff800000u
#define MAX 0x7f7fffffu
#define NAN_BITS 0x7fffffffu
    struct row {
        uint32_t a, b;
        bool unequal;
    };
    static const struct row variable[] = {
        {INF, INF, false},
        {NEG_INF, NEG_INF, false},
        {INF, NEG_INF, true},
        {NEG_INF, INF, true},
        {INF, MAX, true},
        {MAX, MAX, false},
        {MAX, 0xff7fffffu, true},
        {0x7f61b1e6u, 0xff61b1e6u, true}, /* 3e38 and -3e38: the difference overflows to inf */
        {0xff61b1e6u, 0x7f61b1e6u, true},
        {0x3f800000u, 0x40000000u, true},
        {0x40000000u, 0x3f800000u, true},
        {0x3fc00000u, 0x3fc00000u, false},
        {0x3f800000u, 0x3f800001u, true},
        {0, 0x80000000u, false},
        {0x80000000u, 0, false},
        {0x3f800000u, NAN_BITS, false},
        {NAN_BITS, 0x3f800000u, false},
        {NAN_BITS, INF, false},
        {INF, NAN_BITS, false},
        {0xffc00000u, 0x3f800000u, false},
        {NAN_BITS, NAN_BITS, false},
    };
    /* against a finite constant a NaN operand is unequal (IEEE); an infinite one is no
     * finite constant */
    static const struct row constant[] = {
        {0x3f800000u, 0x3f800000u, false},
        {0x40000000u, 0x3f800000u, true},
        {INF, 0x3f800000u, true},
        {NAN_BITS, 0x3f800000u, true},
        {INF, INF, false},
        {NEG_INF, INF, true},
        {MAX, INF, true},
    };
    /* the same answers when the instruction applies a modifier to C: not equal unless the
     * operands, as floats, are equal or either is a NaN */
    static const uint8_t modifiers[] = {SGX535_USE_NEG, SGX535_USE_ABS,
                                        SGX535_USE_NEG | SGX535_USE_ABS};
    uint32_t size, variable_size = 0, constant_size = 0, plain_size[2] = {0}, scrub_size[2] = {0};
    bool unequal, equal;
    for (unsigned shape = 0; shape < 3; shape++) {
        const struct row *rows = shape == 2 ? constant : variable;
        const unsigned count = shape == 2 ? sizeof(constant) / sizeof(constant[0])
                                          : sizeof(variable) / sizeof(variable[0]);
        for (unsigned i = 0; i < count; i++) {
            const struct equal_case value = {shape, false, false, 0},
                                    discard = {shape, true, false, 0};
            CHECK(equal_pair(value, rows[i].a, rows[i].b, &unequal, &equal, &size) &&
                  unequal == rows[i].unequal && equal == !rows[i].unequal);
            if (!i && shape < 2)
                scrub_size[shape] = size;
            if (!i && shape == 2)
                constant_size = size;
            CHECK(equal_pair(discard, rows[i].a, rows[i].b, &unequal, &equal, &size) &&
                  unequal == rows[i].unequal);
        }
    }
    for (unsigned shape = 0; shape < 2; shape++)
        for (unsigned i = 0; i < sizeof(variable) / sizeof(variable[0]); i++) {
            for (unsigned m = 0; m < sizeof(modifiers); m++) {
                const struct equal_case value = {shape, false, false, modifiers[m]};
                uint32_t c = variable[i].b;
                if (modifiers[m] & SGX535_USE_ABS)
                    c &= 0x7fffffffu;
                if (modifiers[m] & SGX535_USE_NEG)
                    c ^= 0x80000000u;
                const float x = f32(variable[i].a), y = f32(c);
                const bool same = x == y || x != x || y != y;
                CHECK(equal_pair(value, variable[i].a, variable[i].b, &unequal, &equal, &size) &&
                      unequal == !same && equal == same);
            }
            /* integer and Boolean compares: the finite rows give the same answers in the plain
             * form */
            if ((variable[i].a & INF) != INF && (variable[i].b & INF) != INF) {
                const struct equal_case value = {shape, false, true, 0},
                                        discard = {shape, true, true, 0};
                CHECK(equal_pair(value, variable[i].a, variable[i].b, &unequal, &equal, &size) &&
                      unequal == variable[i].unequal && equal == !variable[i].unequal);
                plain_size[shape] = size;
                CHECK(equal_pair(discard, variable[i].a, variable[i].b, &unequal, &equal, &size) &&
                      unequal == variable[i].unequal);
            }
        }
    /* A finite constant's and an integer compare are the difference and the movc. A float compare of
     * two variables adds the MAX; two compares per program. */
    variable_size = plain_size[0];
    CHECK(variable_size == constant_size);
    CHECK(scrub_size[0] == plain_size[0] + 2u);
    CHECK(scrub_size[1] == plain_size[1] + 2u);
#undef INF
#undef NEG_INF
#undef MAX
#undef NAN_BITS
}

/* A direct read (the pixel PDS's DOUTT) needs no quad, so the program keeps
 * .skipinv; a bilinear read of the same unit is USE's and clears it. */
static void direct_read_keeps_skipinv(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {0};
    uint16_t x, y, tex;
    CHECK(b != NULL);
    if (!b)
        return;
    key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
    for (unsigned linear = 0; linear < 2; linear++) {
        key.sampler[0].linear = (uint8_t)linear;
        b->n = 0;
        x = add(b, I(.op = SGX535_FS_INPUT));
        y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
        tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {x, y}));
        texel_outputs(b, tex);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        CHECK(body.uses_derivatives == (linear != 0));
        for (uint32_t k = 0; k < body.instruction_count; k++) {
            char text[128];
            CHECK(sgx535_sim_text(body.words[2u * k], body.words[2u * k + 1u], text, sizeof(text)));
            if (strncmp(text, "wdf", 3))
                CHECK(!strstr(text, "skipinv") == (linear && k < quad_end(&body)));
        }
    }
    free(b);
}

/* Past the last gradient a program without control flow skips the quad's invalid pixels, its
 * constant memory's fetch included; one with an IF anywhere runs all of it in them, as the branch
 * takes its condition there. */
static void quad_tail_skips_invalid(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {0};
    CHECK(b != NULL);
    if (!b)
        return;
    key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 1, 0};
    for (unsigned flow = 0; flow < 2; flow++) {
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)), slope = op1(b, SGX535_FS_DDX, x);
        if (flow) {
            add(b, I(.op = SGX535_FS_STORE, .src = {x}));
            add(b, I(.op = SGX535_FS_IF, .src = {add(b, I(.op = SGX535_FS_UNIFORM))}));
            add(b, I(.op = SGX535_FS_STORE, .src = {slope}));
            add(b, I(.op = SGX535_FS_ENDIF));
        }
        const uint16_t fetch = add(b, I(.op = SGX535_FS_FETCH, .src = {x})),
                       lane = add(b, I(.op = SGX535_FS_FETCHC, .src = {fetch})),
                       last = flow ? add(b, I(.op = SGX535_FS_LOAD)) : slope;
        outputs(b, lane, op2(b, SGX535_FS_MUL, last, x), lane, lane);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        const uint32_t end = quad_end(&body);
        unsigned skipping = 0, others = 0;
        for (uint32_t k = end; k < body.instruction_count; k++) {
            char text[128];
            CHECK(sgx535_sim_text(body.words[2u * k], body.words[2u * k + 1u], text, sizeof(text)));
            if (strncmp(text, "wdf", 3))
                *(strstr(text, "skipinv") ? &skipping : &others) += 1u;
        }
        CHECK(end && end < body.instruction_count &&
              (flow ? !skipping : skipping >= 6u && !others));
    }
    free(b);
}

/* UNPCK F16 -> F32 keeps a NaN's sign and payload (mantissa << 13) instead of the host's
 * default NaN (LOOX: 0xfe0f gave 0xffc1e000). */
static void unpack_f16_nan_payload(void)
{
    static const uint32_t in[4] = {0x33befe0fu, 0x00007e01u, 0x00003c00u, 0x0000fc00u};
    static const uint32_t want[4] = {0xffc1e000u, 0x7fc02000u, 0x3f800000u, 0xff800000u};
    uint32_t code[4], count = 0;
    struct sgx535_sim sim;
    const struct sgx535_use_instruction unpack = {
        .opcode = SGX535_USE_UNPCKF32U8,
        .end = 1,
        .scale = 1,
        .format = 5,
        .dst = {SGX535_USE_R, 4, 0},
        .src = {{SGX535_USE_R, 0, 0}, {SGX535_USE_R, 0, 0}, {SGX535_USE_R, 0, 0}}};
    CHECK(sgx535_use_append(code, &count, 2, &unpack) == SGX535_USE_OK && count == 1);
    memset(&sim, 0, sizeof(sim));
    for (unsigned p = 0; p < 4; p++)
        sim.pixel[p].r[0] = in[p];
    CHECK(sgx535_sim_run(&sim, code, count));
    for (unsigned p = 0; p < 4; p++)
        CHECK(sim.pixel[p].r[4] == want[p]);
}

/* ---- a padded cube's read ------------------------------------------------------------------ */
/* A cube of a side N that is not a power of two, stored as the cube of the side P above it
 * (sgx535_fs_padded): the compiled read runs on the USE model, whose texture unit is the stored
 * cube. A logical texel has alpha 255 and a colour naming its face, level and place; the
 * padding reads zero in every channel, so a tap that reaches it cannot go unseen. The result
 * must be the texel of the logical N cube that GL's rules name (the face by Mesa's rule, the
 * in-face coordinates clamped to the texel centres, the LOD from the cube-map quotient rule),
 * which is computed here in double on the logical cube alone. */
struct cube_case {
    unsigned n, p, levels;
    bool min_linear, mag_linear;
    bool guarded;    /* the read inside an IF */
    unsigned form;   /* enum sgx535_fs_padded */
    unsigned first;  /* a POT_BASE read's first level */
    float lod[4];    /* a power-of-two read's sampler bias, MIN_LOD, MAX_LOD and bias limit */
    bool mip_linear; /* a power-of-two read's *_MIPMAP_LINEAR */
    unsigned result; /* a power-of-two read's texel: U8X4, F16X4 or F32X4 */
};
struct cube_unit {
    const struct sgx535_sim *sim;
    const struct cube_case *c;
    unsigned lodm;      /* the SMP mode the form must issue */
    unsigned reads;     /* the unit's reads */
    unsigned chosen[4]; /* the level it read, per pixel */
};
static unsigned cube_compared, cube_skipped;

static unsigned cube_side(unsigned n, unsigned level)
{
    return n >> level ? n >> level : 1u;
}
static unsigned cube_stored(unsigned n)
{
    unsigned p = 1;
    while (p < n)
        p *= 2u;
    return p;
}

/* The face of Q by Mesa's rule (Z, then Y, else X; GL order +X -X +Y -Y +Z -Z), the in-face
 * coordinates in [0, 1] and the major component's magnitude. */
static unsigned cube_face(const double q[3], double *u, double *v, double *major)
{
    const double a[3] = {fabs(q[0]), fabs(q[1]), fabs(q[2])};
    const unsigned axis = a[2] >= fmax(a[0], a[1]) ? 2u : a[1] >= fmax(a[0], a[2]) ? 1u : 0u;
    const unsigned face = 2u * axis + (q[axis] < 0.0 ? 1u : 0u);
    const double sc[6] = {-q[2], q[2], q[0], q[0], q[0], -q[0]},
                 tc[6] = {-q[1], -q[1], q[2], -q[2], -q[1], -q[1]};
    *major = a[axis];
    *u = (sc[face] / *major + 1.0) / 2.0;
    *v = (tc[face] / *major + 1.0) / 2.0;
    return face;
}

/* The direction at (S, T) of FACE's own plane, the major component one. */
static void cube_unproject(unsigned face, double s, double t, double q[3])
{
    const double sc = 2.0 * s - 1.0, tc = 2.0 * t - 1.0;
    const double all[6][3] = {{1, -tc, -sc}, {-1, -tc, sc}, {sc, 1, tc},
                              {sc, -1, -tc}, {sc, -tc, 1},  {-sc, -tc, -1}};
    memcpy(q, all[face], sizeof(all[face]));
}

/* The texel (X, Y) of FACE at LEVEL, SIDE a side: alpha 255, and zero in the padding. */
static void cube_texel(unsigned face, unsigned level, unsigned side, int x, int y, double rgba[4])
{
    const double span = side > 1u ? (double)(side - 1u) : 1.0;
    if (x >= (int)side || y >= (int)side) {
        rgba[0] = rgba[1] = rgba[2] = rgba[3] = 0.0;
        return;
    }
    rgba[0] = 255.0 * x / span, rgba[1] = 255.0 * y / span;
    rgba[2] = 16.0 + 32.0 * face + 4.0 * level, rgba[3] = 255.0;
}

/* A level of STORED texels a side, SIDE of them logical, read at U, V in [0, 1] with the cube's
 * clamp to the edge, nearest or bilinear. */
static void cube_sample(unsigned face, unsigned level, unsigned side, unsigned stored, double u,
                        double v, bool linear, double out[4])
{
    const double w = (double)stored, half = 0.5 / w;
    u = fmin(fmax(u, half), 1.0 - half), v = fmin(fmax(v, half), 1.0 - half);
    if (!linear) {
        cube_texel(face, level, side, (int)floor(u * w), (int)floor(v * w), out);
        return;
    }
    const double x = u * w - 0.5, y = v * w - 0.5;
    const int ix = (int)floor(x), iy = (int)floor(y), last = (int)stored - 1;
    const double fx = x - ix, fy = y - iy;
    out[0] = out[1] = out[2] = out[3] = 0.0;
    for (int dy = 0; dy < 2; dy++)
        for (int dx = 0; dx < 2; dx++) {
            double t[4];
            cube_texel(face, level, side,
                       ix + dx < 0      ? 0
                       : ix + dx > last ? last
                                        : ix + dx,
                       iy + dy < 0      ? 0
                       : iy + dy > last ? last
                                        : iy + dy,
                       t);
            for (unsigned k = 0; k < 4; k++)
                out[k] += t[k] * (dx ? fx : 1.0 - fx) * (dy ? fy : 1.0 - fy);
        }
}

static uint32_t cube_dword(const double rgba[4])
{
    uint32_t b[4];
    for (unsigned k = 0; k < 4; k++)
        b[k] = (uint32_t)lrint(fmin(fmax(rgba[k], 0.0), 255.0));
    return b[2] | b[1] << 8 | b[0] << 16 | b[3] << 24; /* B8G8R8A8: R in byte 2 */
}

/* A power-of-two chain read at LOD levels above level 0: GL's nearest rule or the blend of two
 * levels. Returns the level, of a blend the lower one. */
static unsigned cube_chain_sample(const struct cube_case *cc, unsigned face, double u, double v,
                                  double lod, double out[4])
{
    const double last = (double)(cc->levels - 1u);
    double above[4];
    lod = fmin(fmax(lod, 0.0), last);
    const unsigned level =
        (unsigned)(cc->mip_linear ? floor(lod) : fmax(ceil(lod + 0.5) - 1.0, 0.0));
    cube_sample(face, level, cube_side(cc->n, level), cube_side(cc->n, level), u, v, cc->min_linear,
                out);
    if (cc->mip_linear && level + 1u < cc->levels) {
        cube_sample(face, level + 1u, cube_side(cc->n, level + 1u), cube_side(cc->n, level + 1u), u,
                    v, cc->min_linear, above);
        for (unsigned k = 0; k < 4; k++)
            out[k] += (above[k] - out[k]) * (lod - (double)level);
    }
    return level;
}

/* The dword of PLANE of a texel of CC's result, its channels rounded to steps of 255. */
static uint32_t cube_plane(const struct cube_case *cc, unsigned plane, const double rgba[4])
{
    float x[4];
    for (unsigned k = 0; k < 4; k++)
        x[k] = (float)(rint(rgba[k]) / 255.0);
    return cc->result == SGX535_FS_RESULT_F32X4 ? sgx535_sim_bits(x[plane])
           : cc->result == SGX535_FS_RESULT_F16X4
               ? half_bits(x[2u * plane]) | half_bits(x[2u * plane + 1u]) << 16
               : cube_dword(rgba);
}

/* The sampler's bias as GL and a POT_CHAIN's words add it: within the limit. */
static double cube_sampler_bias(const struct cube_case *cc)
{
    return fmin(fmax((double)cc->lod[0], -(double)cc->lod[3]), (double)cc->lod[3]);
}

/* Whether the draw has USE clamp a POT_CHAIN's level to MIN_LOD without a bias in the shader. */
static bool cube_clamped(const struct cube_case *cc)
{
    return cc->form == SGX535_FS_PADDED_POT_CHAIN && cc->lod[1] > 0.0f && cc->lod[1] < 1.0f;
}

/* The draw's LOD constant K: a POT_CHAIN's clamps are those ahead of its words' bias. */
static float cube_lod_constant(const struct cube_case *cc, unsigned k)
{
    return cc->form == SGX535_FS_PADDED_POT_CHAIN && (k == 1 || k == 2)
               ? (float)((double)cc->lod[k] - cube_sampler_bias(cc))
               : cc->lod[k];
}

/* The texture unit on the stored cube. The face of a rebuilt direction must be one whatever
 * the tie rule; a padded chain's LOD is a level number, read nearest; where min and mag differ the
 * sign of the LOD picks. A power-of-two chain is read at the LOD, to which a POT_CHAIN's words add
 * the sampler's bias, every plane of a pixel at the same level. */
static uint32_t cube_unit_read(void *data, unsigned sampler, unsigned plane, const float c[3],
                               unsigned dim)
{
    struct cube_unit *unit = data;
    const struct cube_case *cc = unit->c;
    const double q[3] = {c[0], c[1], c[2]}, lod = (double)unit->sim->smp_lod;
    double u, v, major, out[4];
    unsigned face, level = 0;
    bool linear = cc->min_linear;
    (void)sampler;
    CHECK(dim == 3 && unit->sim->smp_lodm == unit->lodm);
    unit->reads++;
    face = cube_face(q, &u, &v, &major);
    if (cc->form >= SGX535_FS_PADDED_POT_CHAIN) {
        level = cube_chain_sample(
            cc, face, u, v,
            lod + (cc->form == SGX535_FS_PADDED_POT_CHAIN ? cube_sampler_bias(cc) : 0.0), out);
        CHECK(!plane || unit->chosen[unit->sim->smp_pixel] == level);
        unit->chosen[unit->sim->smp_pixel] = level;
        return cube_plane(cc, plane, out);
    }
    for (unsigned k = 0; k < 3; k++)
        CHECK(k == face / 2u || fabs(q[k]) < major);
    if (cc->form == SGX535_FS_PADDED_CHAIN) {
        CHECK(lod == floor(lod) && lod >= 0.0 && lod <= (double)(cc->levels - 1u));
        level = (unsigned)lod;
    } else if (cc->form == SGX535_FS_PADDED_FILTER)
        linear = lod > 0.0 ? cc->min_linear : cc->mag_linear;
    unit->chosen[unit->sim->smp_pixel] = level;
    cube_sample(face, level, cube_side(cc->n, level), cc->p >> level, u, v, linear, out);
    return cube_dword(out);
}

/* GL's lambda for the direction Q of a quad whose rates are DX and DY: Mesa's quotient rule on
 * Q's own face (nir_lower_tex.c lower_gradient_cube_map). */
static double cube_lambda(unsigned n, const double q[3], const double dx[3], const double dy[3])
{
    static const unsigned order[3][3] = {{1, 2, 0}, {0, 2, 1}, {0, 1, 2}};
    const double a[3] = {fabs(q[0]), fabs(q[1]), fabs(q[2])}, *rate[2] = {dx, dy};
    const unsigned axis = a[2] >= fmax(a[0], a[1]) ? 2u : a[1] >= fmax(a[0], a[2]) ? 1u : 0u;
    const unsigned *o = order[axis];
    double m = 0.0;
    for (unsigned r = 0; r < 2; r++) {
        double sum = 0.0;
        for (unsigned k = 0; k < 2; k++) {
            const double e = (rate[r][o[k]] - q[o[k]] * rate[r][o[2]] / q[o[2]]) / q[o[2]];
            sum += e * e;
        }
        m = fmax(m, sum);
    }
    return 0.5 * log2((double)n * (double)n / 4.0 * m);
}

/* GL's value of the logical cube at Q for LAMBDA, which picks a chain's level (nearest rule)
 * and the filter of a form that has two; LINEAR: whether bilinear won. */
static void cube_reference(const struct cube_case *cc, const double q[3], double lambda,
                           double out[4], unsigned *level, bool *linear)
{
    double u, v, major, at;
    const unsigned face = cube_face(q, &u, &v, &major);
    *level = 0;
    *linear = cc->min_linear || cc->mip_linear;
    if (cc->form >= SGX535_FS_PADDED_POT_CHAIN) {
        *level = cube_chain_sample(cc, face, u, v, fmax(lambda, 0.0) + (double)cc->first, out);
        return;
    }
    if (cc->form == SGX535_FS_PADDED_CHAIN) {
        at = lambda <= 0.5 ? 0.0 : ceil(lambda + 0.5) - 1.0;
        *level = at > (double)(cc->levels - 1u) ? cc->levels - 1u : (unsigned)at;
    } else if (cc->form == SGX535_FS_PADDED_FILTER)
        *linear = lambda > 0.0 ? cc->min_linear : cc->mag_linear;
    cube_sample(face, *level, cube_side(cc->n, *level), cube_side(cc->n, *level), u, v, *linear,
                out);
}

/* The padded read of a cube as a program: the direction a varying's first three components, a
 * fourth the bias or the LOD where COMP has one. */
static void cube_program(struct builder *b, unsigned comp, const struct cube_case *cc,
                         struct sgx535_fs_program *out, uint32_t *code,
                         enum sgx535_fs_status expect)
{
    struct sgx535_fs_key key = {0};
    uint16_t c[4], tex;
    b->n = 0;
    for (unsigned k = 0; k < (comp ? 4u : 3u); k++)
        c[k] = add(b, I(.op = SGX535_FS_INPUT, .comp = (uint8_t)k));
    key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, comp ? 4u : 3u, 0};
    key.sampler[0].padded_cube = (uint8_t)cc->form;
    key.sampler[0].padded_levels = (uint8_t)(cc->form == SGX535_FS_PADDED_POT_CHAIN ? 0u
                                             : cc->form >= SGX535_FS_PADDED_CHAIN   ? cc->levels
                                                                                    : 1u);
    key.sampler[0].padded_first = (uint8_t)cc->first;
    key.sampler[0].padded_min = cube_clamped(cc);
    key.sampler[0].result = (uint8_t)cc->result;
    for (unsigned k = 0; cc->guarded && k < 4; k++)
        add(b, I(.op = SGX535_FS_STORE, .index = (uint16_t)k, .src = {constf(b, 0.0f)}));
    if (cc->guarded)
        add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, c[0], constf(b, 0.0f))}));
    tex = add(b, I(.op = SGX535_FS_TEX, .dim = 3, .comp = (uint8_t)comp,
                   .src = {c[0], c[1], c[2], c[3]}));
    for (unsigned k = 0; k < 4; k++)
        c[k] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex}));
    if (cc->guarded) {
        for (unsigned k = 0; k < 4; k++)
            add(b, I(.op = SGX535_FS_STORE, .index = (uint16_t)k, .src = {c[k]}));
        add(b, I(.op = SGX535_FS_ENDIF));
        for (unsigned k = 0; k < 4; k++)
            c[k] = add(b, I(.op = SGX535_FS_LOAD, .index = (uint16_t)k));
    }
    outputs(b, c[0], c[1], c[2], c[3]);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, out) == expect);
    if (expect != SGX535_FS_OK)
        return;
    memcpy(code, out->words, 8u * out->instruction_count);
    code[2u * out->instruction_count] = 0;
    code[2u * out->instruction_count + 1u] = 0xf8040140u;
}

/* One quad of directions Q through P (CODE: its words and an END). EXTRA is the bias or LOD
 * of COMP's form; the reference takes GL's lambda from the quad, plus the bias, or EXPLICIT
 * where the LOD is the read's. A nearest read a rounding from a texel's edge, and a LOD a
 * rounding from a threshold, may fall either way and are not compared. */
static void cube_quad(const struct sgx535_fs_program *p, const uint32_t *code,
                      const struct cube_case *cc, unsigned comp, double q[4][3], float extra)
{
    static struct sgx535_sim sim;
    struct cube_unit unit = {
        .c = cc, .lodm = cc->form == SGX535_FS_PADDED_REMAP && comp != SGX535_FS_TEX_LOD ? 0u : 2u};
    double rate[2][3];
    memset(&sim, 0, sizeof(sim));
    unit.sim = &sim;
    sim.sample = cube_unit_read, sim.sample_data = &unit;
    for (uint32_t k = 1; k < p->constant_count; k++) {
        const struct sgx535_fs_constant *c = &p->constant[k];
        const unsigned level = c->value >> 1 & 15u;
        const bool pot = cc->form >= SGX535_FS_PADDED_POT_CHAIN;
        CHECK(c->kind == SGX535_FS_CONSTANT_TEXTURE || c->kind == SGX535_FS_CONSTANT_LITERAL ||
              (pot ? c->kind == SGX535_FS_CONSTANT_LOD ||
                         (c->kind == SGX535_FS_CONSTANT_TEXSIZE && (c->value & 3u) == 3u)
                   : c->kind == SGX535_FS_CONSTANT_CUBE_SCALE));
        CHECK(c->kind != SGX535_FS_CONSTANT_CUBE_SCALE || level < cc->levels || !cc->levels);
        sim.sa[k] = c->kind == SGX535_FS_CONSTANT_TEXTURE ? 0x7e000000u | (c->value & 12u)
                    : c->kind == SGX535_FS_CONSTANT_LOD
                        ? sgx535_sim_bits(cube_lod_constant(cc, c->value & 3u))
                    : c->kind == SGX535_FS_CONSTANT_TEXSIZE
                        ? sgx535_sim_bits(log2f((float)cc->n) - 1.0f)
                    : c->kind == SGX535_FS_CONSTANT_CUBE_SCALE
                        ? sgx535_sim_bits(c->value & 1u ? 2.0f / (float)(cc->p >> level)
                                                        : (float)cube_side(cc->n, level))
                        : c->value;
    }
    for (unsigned px = 0; px < 4; px++) {
        for (unsigned k = 0; k < 3; k++)
            sim.pixel[px].pa[p->iteration[0].pa + k] = sgx535_sim_bits((float)q[px][k]);
        if (comp)
            sim.pixel[px].pa[p->iteration[0].pa + 3u] = sgx535_sim_bits(extra);
    }
    /* the model's gradient: top right less top left, bottom left less top left, in F32 */
    for (unsigned k = 0; k < 3; k++) {
        rate[0][k] = (double)((float)q[1][k] - (float)q[0][k]);
        rate[1][k] = (double)((float)q[2][k] - (float)q[0][k]);
    }
    CHECK(sgx535_sim_run(&sim, code, p->instruction_count + 1u));
    CHECK(unit.reads ==
          4u * sgx535_fs_planes(&(struct sgx535_fs_sampler){.result = (uint8_t)cc->result}));
    for (unsigned px = 0; px < 4; px++) {
        const double q32[3] = {(double)(float)q[px][0], (double)(float)q[px][1],
                               (double)(float)q[px][2]};
        double lambda = comp == SGX535_FS_TEX_LOD ? (double)extra
                        : cc->form == SGX535_FS_PADDED_REMAP
                            ? 0.0
                            : cube_lambda(cc->n, q32, rate[0], rate[1]) +
                                  (comp == SGX535_FS_TEX_BIAS ? (double)extra : 0.0);
        if (cc->form == SGX535_FS_PADDED_POT_BASE ||
            (cc->form == SGX535_FS_PADDED_POT_CHAIN && comp == SGX535_FS_TEX_BIAS)) {
            /* GL 2.1 3.8.8 from the first level: its size's lambda, the summed bias within the
             * limit, MIN/MAX_LOD */
            const double bias = (comp == SGX535_FS_TEX_BIAS ? (double)extra : 0.0) + cc->lod[0];
            lambda = cube_lambda(cc->n, q32, rate[0], rate[1]) - (double)cc->first +
                     fmin(fmax(bias, -(double)cc->lod[3]), (double)cc->lod[3]);
            lambda = fmin(fmax(lambda, (double)cc->lod[1]), (double)cc->lod[2]);
        } else if (cc->form == SGX535_FS_PADDED_POT_CHAIN) {
            lambda += cube_sampler_bias(cc);
            if (cube_clamped(cc))
                lambda = fmax(lambda, (double)cc->lod[1]);
        }
        double want[4], u, v, major, threshold = 0.0;
        uint32_t got = 0, expected;
        unsigned level;
        bool linear, skip = false;
        cube_reference(cc, q32, lambda, want, &level, &linear);
        expected = cube_dword(want);
        for (unsigned ch = 0; ch < 4; ch++)
            got |= (uint32_t)lrintf(255.0f * body_channel(p, &sim.pixel[px], ch))
                   << (ch == 2   ? 0
                       : ch == 1 ? 8
                       : ch == 0 ? 16
                                 : 24);
        if (cc->form >= SGX535_FS_PADDED_POT_CHAIN ? !cc->min_linear : !linear) {
            const double side = (double)cube_side(cc->n, level);
            cube_face(q32, &u, &v, &major);
            for (unsigned k = 0; k < 2; k++) {
                const double x = fmin(fmax(k ? v : u, 0.5 / side), 1.0 - 0.5 / side) * side;
                skip |= fabs(x - rint(x)) > 0.0 && fabs(x - rint(x)) < 2e-3;
            }
        }
        if (cc->form >= SGX535_FS_PADDED_CHAIN && comp != SGX535_FS_TEX_LOD && !cc->mip_linear)
            threshold = lambda - 0.5, skip |= fabs(threshold - rint(threshold)) < 1e-3;
        else if (cc->form == SGX535_FS_PADDED_FILTER)
            skip |= fabs(lambda) < 1e-3;
        if (skip) {
            cube_skipped++;
            continue;
        }
        cube_compared++;
        if (linear)
            for (unsigned ch = 0; ch < 4; ch++) {
                const unsigned sh = ch == 2 ? 0u : ch == 1 ? 8u : ch == 0 ? 16u : 24u;
                CHECK(abs((int)(got >> sh & 255u) - (int)(expected >> sh & 255u)) <= 1);
            }
        else
            CHECK(got == expected);
        CHECK(cc->form < SGX535_FS_PADDED_CHAIN || cc->mip_linear || unit.chosen[px] == level);
    }
}

/* Quads of the directions Q (COUNT of them, the last quad completed with the first). */
static void cube_directions(const struct sgx535_fs_program *p, const uint32_t *code,
                            const struct cube_case *cc, unsigned comp, double (*q)[3],
                            unsigned count, float extra)
{
    for (unsigned at = 0; at < count; at += 4) {
        double quad[4][3];
        for (unsigned k = 0; k < 4; k++)
            memcpy(quad[k], q[at + k < count ? at + k : 0], sizeof(quad[k]));
        cube_quad(p, code, cc, comp, quad, extra);
    }
}

/* The quad of the face's point (0.13, 0.43) with the pixel to the right RHO texels of level 0
 * along S (when ALONG_S) and the one below as far along T (when ALONG_T): a rate of RHO. */
static void cube_gradient(const struct sgx535_fs_program *p, const uint32_t *code,
                          const struct cube_case *cc, unsigned comp, unsigned face, double rho,
                          bool along_s, bool along_t, float extra)
{
    const double step = rho / (double)cc->n;
    double quad[4][3];
    for (unsigned px = 0; px < 4; px++)
        cube_unproject(face, 0.13 + (px & 1u && along_s ? step : 0.0),
                       0.43 + (px >> 1 && along_t ? step : 0.0), quad[px]);
    cube_quad(p, code, cc, comp, quad, extra);
    /* the same rates where the pixel to the right, the one below or both lie on another face */
    for (unsigned edge = 1; edge < 4 && cc->form >= SGX535_FS_PADDED_POT_CHAIN; edge++) {
        for (unsigned px = 0; px < 4; px++)
            cube_unproject(
                face, (edge & 1u ? 1.0 - 0.4 * step : 0.13) + (px & 1u && along_s ? step : 0.0),
                (edge & 2u ? 1.0 - 0.4 * step : 0.43) + (px >> 1 && along_t ? step : 0.0),
                quad[px]);
        cube_quad(p, code, cc, comp, quad, extra);
    }
}

/* The directions of every face on a grid of in-face coordinates (outside the face, on its edge
 * and at the first and last texel's centre, inside it), then the directions of the tied
 * faces: every (x, y, z) of -1, 0 and 1. */
static unsigned cube_grid(double (*q)[3], unsigned n)
{
    const double edge = 0.5 / (double)n,
                 coord[8] = {-0.1, 0.0, edge, 0.13, 0.5, 1.0 - edge, 1.0, 1.1};
    unsigned count = 0;
    for (unsigned face = 0; face < 6; face++)
        for (unsigned s = 0; s < 8; s++)
            for (unsigned t = 0; t < 8; t++)
                cube_unproject(face, coord[s], coord[t], q[count++]);
    for (int x = -1; x <= 1; x++)
        for (int y = -1; y <= 1; y++)
            for (int z = -1; z <= 1; z++)
                if (x || y || z)
                    q[count][0] = x, q[count][1] = y, q[count][2] = z, count++;
    return count;
}

/* The words' READS of the texture (at a replace-mode LOD or not) and their GRADIENTS, from the
 * model's text; QUAD: they need the quad's invalid pixels (no .skipinv). */
static void cube_words(const struct sgx535_fs_program *p, unsigned reads, unsigned gradients,
                       bool replace, bool quad)
{
    unsigned smp = 0, grad = 0;
    const uint32_t end = quad_end(p);
    for (uint32_t k = 0; k < p->instruction_count; k++) {
        char text[128];
        CHECK(sgx535_sim_text(p->words[2u * k], p->words[2u * k + 1u], text, sizeof(text)));
        if (strstr(text, "smp3d")) {
            smp++;
            CHECK(!strstr(text, "skipinv") && !!strstr(text, "replace") == replace);
        } else if (!strncmp(text, "fds", 3))
            grad++;
        else if (strncmp(text, "wdf", 3))
            /* the words skip the quad's invalid pixels only where nothing needs them */
            CHECK(!strstr(text, "skipinv") == (quad && k < end));
    }
    CHECK(smp == reads && grad == gradients);
}

/* The forms USE cannot make of a padded cube are refused by name, those it can inside uniform
 * control flow are not. */
static void padded_cube_refusals(struct builder *b, struct sgx535_fs_program *program,
                                 uint32_t *code)
{
    static const struct {
        struct cube_case c;
        unsigned comp;
        bool refused;
    } forms[] = {
        /* a chain reads its level from the gradients alone, over 2 to 10 levels */
        {{.n = 15, .p = 16, .levels = 4, .form = SGX535_FS_PADDED_CHAIN},
         SGX535_FS_TEX_IMPLICIT,
         0},
        {{.n = 15, .p = 16, .levels = 4, .form = SGX535_FS_PADDED_CHAIN}, SGX535_FS_TEX_BIAS, 1},
        {{.n = 15, .p = 16, .levels = 4, .form = SGX535_FS_PADDED_CHAIN}, SGX535_FS_TEX_LOD, 1},
        {{.n = 15, .p = 16, .levels = 1, .form = SGX535_FS_PADDED_CHAIN},
         SGX535_FS_TEX_IMPLICIT,
         1},
        {{.n = 15, .p = 16, .levels = 2, .form = SGX535_FS_PADDED_CHAIN},
         SGX535_FS_TEX_IMPLICIT,
         0},
        {{.n = 1500, .p = 2048, .levels = 10, .form = SGX535_FS_PADDED_CHAIN},
         SGX535_FS_TEX_IMPLICIT,
         0},
        {{.n = 1500, .p = 2048, .levels = 11, .form = SGX535_FS_PADDED_CHAIN},
         SGX535_FS_TEX_IMPLICIT,
         0},
        {{.n = 1500, .p = 2048, .levels = 12, .form = SGX535_FS_PADDED_CHAIN},
         SGX535_FS_TEX_IMPLICIT,
         1},
        /* a first level of its own needs one */
        {{.n = 16, .p = 16, .levels = 1, .form = SGX535_FS_PADDED_POT_BASE, .first = 1},
         SGX535_FS_TEX_IMPLICIT,
         1},
        /* inside an IF that every pixel runs alike */
        {{.n = 15, .p = 16, .levels = 1, .guarded = true, .form = SGX535_FS_PADDED_REMAP},
         SGX535_FS_TEX_IMPLICIT,
         0},
        {{.n = 15, .p = 16, .levels = 1, .guarded = true, .form = SGX535_FS_PADDED_REMAP},
         SGX535_FS_TEX_LOD,
         0},
        {{.n = 15, .p = 16, .levels = 1, .guarded = true, .form = SGX535_FS_PADDED_FILTER},
         SGX535_FS_TEX_LOD,
         0},
        {{.n = 15, .p = 16, .levels = 1, .guarded = true, .form = SGX535_FS_PADDED_FILTER},
         SGX535_FS_TEX_IMPLICIT,
         0},
        {{.n = 15, .p = 16, .levels = 1, .guarded = true, .form = SGX535_FS_PADDED_FILTER},
         SGX535_FS_TEX_BIAS,
         0},
        {{.n = 15, .p = 16, .levels = 4, .guarded = true, .form = SGX535_FS_PADDED_CHAIN},
         SGX535_FS_TEX_IMPLICIT,
         0},
        /* a POT_BASE chain's level from lambda, and its first level alone (no mipmap filter) */
        {{.n = 16,
          .p = 16,
          .levels = 4,
          .guarded = true,
          .form = SGX535_FS_PADDED_POT_BASE,
          .first = 1},
         SGX535_FS_TEX_IMPLICIT,
         0},
        {{.n = 16,
          .p = 16,
          .levels = 4,
          .guarded = true,
          .form = SGX535_FS_PADDED_POT_BASE,
          .first = 3},
         SGX535_FS_TEX_BIAS,
         0},
    };
    for (unsigned k = 0; k < sizeof(forms) / sizeof(forms[0]); k++) {
        cube_program(b, forms[k].comp, &forms[k].c, program, code,
                     forms[k].refused ? SGX535_FS_ERR_UNSUPPORTED : SGX535_FS_OK);
        CHECK(forms[k].refused
                  ? program->reason &&
                        strstr(program->reason, forms[k].c.form == SGX535_FS_PADDED_POT_BASE
                                                    ? "a cube read from a level above its first"
                                                    : "padded cube")
                  : program->instruction_count > 1);
    }
    /* a padded cube is read in three coordinates, as a plain colour: no 2D read, no depth
     * comparison, no bordered wrap */
    {
        struct sgx535_fs_key key = {0};
        struct sgx535_fs_instruction two = {.op = SGX535_FS_TEX, .dim = 2};
        key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 3, 0};
        for (unsigned shape = 0; shape < 3; shape++) {
            uint16_t x, tex;
            b->n = 0;
            x = add(b, I(.op = SGX535_FS_INPUT, .comp = 0));
            key.sampler[0] = (struct sgx535_fs_sampler){.padded_cube = SGX535_FS_PADDED_REMAP,
                                                        .padded_levels = 1};
            key.sampler[0].compare = shape == 1 ? 4 : 0;
            key.sampler[0].wrap[0] = shape == 2 ? SGX535_FS_WRAP_BORDER : 0;
            two.dim = shape ? 3 : 2;
            two.src[0] = two.src[1] = two.src[2] = x;
            tex = add(b, two);
            outputs(b, add(b, I(.op = SGX535_FS_TEXC, .comp = 0, .src = {tex})), x, x, x);
            CHECK(sgx535_fs_compile(b->ir, b->n, &key, program) == SGX535_FS_ERR_UNSUPPORTED &&
                  program->reason && strstr(program->reason, "padded cube"));
        }
    }
}

/* POT_BASE: a power-of-two cube's chain from its first level (a base level, or level 0 under
 * MIN_LOD's whole part) read through words from level 0 at USE's LOD: GL's lambda at the first
 * level's size, the shader and sampler bias within the limit (either side), MIN/MAX_LOD, up to the
 * last level; levels that end at the first (no mipmap filter, a one-level view) read it without
 * gradients. A POT_CHAIN read (from level 0, the last rows) leaves the sampler's bias to its words,
 * takes a MIN_LOD below 1, and with a shader bias the same level as POT_BASE. rho either side of
 * every threshold of level 0's chain, on one face and across edges. */
static void padded_cube_base(void)
{
    static const unsigned sizes[] = {4, 32, 1024};
    static const float lods[][4] = {{0.0f, 0.0f, 1000.0f, 3.875f},  {1.0f, 0.0f, 15.0f, 3.875f},
                                    {-1.0f, 1.0f, 2.5f, 3.875f},    {5.0f, 0.0f, 15.0f, 3.875f},
                                    {0.0f, 0.0f, 0.0f, 3.875f},     {-5.0f, 0.0f, 15.0f, 3.875f},
                                    {0.0f, -9.0f, -1.0f, 3.875f},   {0.0f, 0.0f, 1000.0f, 3.875f},
                                    {0.0f, -1000.0f, 2.5f, 3.875f}, {0.75f, 0.0f, 15.0f, 3.875f},
                                    {-5.0f, 0.0f, 15.0f, 3.875f},   {5.0f, 0.0f, 15.0f, 3.875f},
                                    {0.0f, 0.75f, 15.0f, 3.875f},   {-5.0f, 0.75f, 15.0f, 3.875f},
                                    {0.5f, 0.25f, 15.0f, 3.875f},   {-0.5f, 0.25f, 15.0f, 3.875f}};
    static const uint8_t results[3] = {SGX535_FS_RESULT_U8X4, SGX535_FS_RESULT_F16X4,
                                       SGX535_FS_RESULT_F32X4}; /* 1, 2 and 4 reads */
    /* of the sampler's 5 and -5 the last two take back what is past the limit, and more */
    static const float shader[5] = {-0.75f, 5.0f, -5.0f, 7.0f, -7.0f};
    const unsigned chain_rows = 7;
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program program;
    static uint32_t code[2u * (SGX535_FS_MAX_WORDS / 2u + 1u)];
    struct cube_case cc;
    unsigned built = 0;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        unsigned levels = 1;
        while (sizes[s] >> levels)
            levels++;
        for (unsigned first = 0; first < levels; first += first + 1u < levels ? 1u : levels)
            for (unsigned one = 0; one < (first && first + 1u < levels ? 2u : 1u); one++)
                for (unsigned comp = 0; comp < 2; comp++)
                    for (unsigned l = 0; l < sizeof(lods) / sizeof(lods[0]); l++) {
                        const bool chain = l >= chain_rows;
                        if (chain && first)
                            continue;
                        cc = (struct cube_case){.n = sizes[s],
                                                .p = sizes[s],
                                                .levels = one ? first + 1u : levels,
                                                .form = chain ? SGX535_FS_PADDED_POT_CHAIN
                                                              : SGX535_FS_PADDED_POT_BASE,
                                                .first = first,
                                                .result = results[(l + s) % 3u]};
                        memcpy(cc.lod, lods[l], sizeof(cc.lod));
                        cc.min_linear = cc.mag_linear = l % 3u == 1u, cc.mip_linear = l % 4u == 3u;
                        cube_program(b, comp, &cc, &program, code, SGX535_FS_OK);
                        cube_words(&program, 1u << (l + s) % 3u,
                                   !chain && first + 1u == cc.levels ? 0u : 6u, true, true);
                        built++;
                        for (unsigned face = 0; face < 6; face++)
                            for (unsigned k = 0; k <= levels + 1; k++)
                                for (unsigned side = 0; side < 2; side++)
                                    for (unsigned a = 0; a < (comp ? 5u : 1u); a++)
                                        cube_gradient(&program, code, &cc, comp, face,
                                                      exp2((double)k - 0.5) * (side ? 1.07 : 0.93),
                                                      face & 1u, true, comp ? shader[a] : 0.0f);
                    }
    }
    /* a LOD of the shader's own, and a first level past the chain, are refused */
    cc = (struct cube_case){
        .n = 32, .p = 32, .levels = 6, .form = SGX535_FS_PADDED_POT_BASE, .first = 2};
    cube_program(b, SGX535_FS_TEX_LOD, &cc, &program, code, SGX535_FS_ERR_UNSUPPORTED);
    cc.first = 6;
    cube_program(b, SGX535_FS_TEX_IMPLICIT, &cc, &program, code, SGX535_FS_ERR_UNSUPPORTED);
    printf("padded cube from a first level: %u programs, %u reads compared\n", built,
           cube_compared);
    free(b);
}

static void padded_cube_in_use(void)
{
    static const unsigned sizes[] = {3, 5, 15, 21, 50, 63, 127};
    /* the chains, up to the longest a padded cube has: 2047, eleven levels */
    static const unsigned chain_sizes[] = {3, 5, 15, 21, 50, 63, 1500, 4, 32, 1024};
    static double q[512][3];
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program program;
    static uint32_t code[2u * (SGX535_FS_MAX_WORDS / 2u + 1u)];
    struct cube_case cc;
    CHECK(b != NULL);
    if (!b)
        return;
    /* REMAP: one level, min and mag alike; the unit's own LOD does not matter */
    for (unsigned comp = 0; comp < 3; comp++) {
        cc = (struct cube_case){.form = SGX535_FS_PADDED_REMAP};
        cube_program(b, comp, &cc, &program, code, SGX535_FS_OK);
        cube_words(&program, 1, 0, comp == SGX535_FS_TEX_LOD, comp != SGX535_FS_TEX_LOD);
        CHECK(program.uses_derivatives == (comp != SGX535_FS_TEX_LOD));
        printf("padded cube, one level, comp %u: %u instructions, %u temps, %u SA\n", comp,
               (unsigned)program.instruction_count, (unsigned)program.temps,
               (unsigned)program.constant_count);
        for (unsigned s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++)
            for (unsigned linear = 0; linear < 2; linear++) {
                const unsigned count = cube_grid(q, sizes[s]);
                cc.n = sizes[s], cc.p = cube_stored(cc.n), cc.levels = 1;
                cc.min_linear = cc.mag_linear = linear;
                cube_directions(&program, code, &cc, comp, q, count,
                                comp == SGX535_FS_TEX_BIAS ? 0.75f : -1.25f);
            }
    }
    /* FILTER: min and mag differ, so the LOD picks (rho 1 is lambda 0); the rate in x, y or both */
    for (unsigned comp = 0; comp < 3; comp++) {
        cc = (struct cube_case){.form = SGX535_FS_PADDED_FILTER};
        cube_program(b, comp, &cc, &program, code, SGX535_FS_OK);
        cube_words(&program, 1, comp == SGX535_FS_TEX_LOD ? 0 : 6, true, comp != SGX535_FS_TEX_LOD);
        printf("padded cube, two filters, comp %u: %u instructions, %u temps, %u SA\n", comp,
               (unsigned)program.instruction_count, (unsigned)program.temps,
               (unsigned)program.constant_count);
        for (unsigned s = 1; s < sizeof(sizes) / sizeof(sizes[0]); s++)
            for (unsigned order = 0; order < 2; order++) {
                static const float lods[] = {-2.0f, -0.25f, 0.25f, 3.0f};
                static const struct {
                    double rho;
                    float bias;
                } biased[] = {{0.5, 1.5f}, {0.5, 0.25f}, {2.0, -1.5f}, {2.0, -0.25f}, {2.0, 0.5f}};
                cc.n = sizes[s], cc.p = cube_stored(cc.n), cc.levels = 1;
                cc.min_linear = order, cc.mag_linear = !order;
                if (comp == SGX535_FS_TEX_LOD)
                    for (unsigned l = 0; l < sizeof(lods) / sizeof(lods[0]); l++) {
                        const unsigned count = cube_grid(q, cc.n);
                        cube_directions(&program, code, &cc, comp, q, count, lods[l]);
                    }
                else
                    for (unsigned face = 0; face < 6; face++)
                        for (unsigned axes = 0; axes < 3; axes++)
                            for (unsigned r = 0; r < 5u; r++) {
                                static const double rho[] = {0.5, 0.95, 1.05, 2.0, 8.0};
                                cube_gradient(&program, code, &cc, comp, face,
                                              comp ? biased[r].rho : rho[r], axes != 1, axes != 0,
                                              comp ? biased[r].bias : 0.0f);
                            }
            }
    }
    /* CHAIN: NEAREST_MIPMAP_NEAREST over every level of the logical chain, rho either side of
     * each of GL's thresholds, 2^(k - 1/2) */
    /* POT_CHAIN: a power-of-two cube's chain, N = P (the last three sizes), under every pair of an
     * image and a mipmap filter */
    for (unsigned s = 0; s < sizeof(chain_sizes) / sizeof(chain_sizes[0]); s++) {
        const bool pot = !(chain_sizes[s] & (chain_sizes[s] - 1u));
        unsigned levels = 1;
        while (chain_sizes[s] >> levels)
            levels++;
        cc = (struct cube_case){.n = chain_sizes[s],
                                .p = cube_stored(chain_sizes[s]),
                                .levels = levels,
                                .form = pot ? SGX535_FS_PADDED_POT_CHAIN : SGX535_FS_PADDED_CHAIN};
        cube_program(b, 0, &cc, &program, code, SGX535_FS_OK);
        cube_words(&program, 1, 6, true, true);
        printf("padded cube, %u levels: %u instructions, %u temps, %u SA\n", levels,
               (unsigned)program.instruction_count, (unsigned)program.temps,
               (unsigned)program.constant_count);
        for (unsigned k = 0; k < 6u * (pot ? 4u : 1u); k++)
            for (unsigned axes = 0; axes < 3; axes++) {
                const unsigned face = k % 6u;
                cc.min_linear = cc.mag_linear = k / 6u & 1u, cc.mip_linear = k / 12u;
                cube_gradient(&program, code, &cc, 0, face, 0.25, axes != 1, axes != 0, 0);
                cube_gradient(&program, code, &cc, 0, face, 0.5, axes != 1, axes != 0, 0);
                for (unsigned l = 0; l <= levels + 1; l++)
                    for (unsigned side = 0; side < 2; side++)
                        cube_gradient(&program, code, &cc, 0, face,
                                      exp2((double)l - 0.5) * (side ? 1.07 : 0.93), axes != 1,
                                      axes != 0, 0);
            }
    }
    padded_cube_refusals(b, &program, code);
    printf("padded cube: %u reads compared, %u at a rounding's edge left out\n", cube_compared,
           cube_skipped);
    CHECK(cube_compared > 20000 && cube_skipped * 20u < cube_compared);
    free(b);
}

/* A read that is no padded cube's keeps pinned words: the 2D read and the power-of-two cube
 * read, implicit, biased and by LOD, as FNV-1a hashes of the body's words. A deliberate change
 * to the texture read's words updates these. The implicit 2D read is the PDS's: no body words. The
 * others are the sample and its wait; every texel is the colour's bytes (color_word_rounding). */
static void unpadded_reads_keep_words(void)
{
    static const struct {
        unsigned dim, comp, instructions;
        uint32_t hash;
    } golden[] = {
        {2, SGX535_FS_TEX_IMPLICIT, 0, 2166136261u}, {2, SGX535_FS_TEX_BIAS, 2, 0xf8458c8bu},
        {2, SGX535_FS_TEX_LOD, 2, 0x742bab8bu},      {3, SGX535_FS_TEX_IMPLICIT, 2, 0xd6e14769u},
        {3, SGX535_FS_TEX_BIAS, 2, 0xe78fd5d2u},     {3, SGX535_FS_TEX_LOD, 2, 0x6ba9b6d2u},
    };
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program program;
    CHECK(b != NULL);
    for (unsigned k = 0; b && k < sizeof(golden) / sizeof(golden[0]); k++) {
        struct sgx535_fs_key key = {0};
        uint16_t c[4], tex;
        uint32_t hash = 2166136261u;
        b->n = 0;
        key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 4, 0};
        for (unsigned j = 0; j < 4; j++)
            c[j] = add(b, I(.op = SGX535_FS_INPUT, .comp = (uint8_t)j));
        tex = add(b, I(.op = SGX535_FS_TEX, .dim = (uint8_t)golden[k].dim,
                       .comp = (uint8_t)golden[k].comp, .src = {c[0], c[1], c[2], c[3]}));
        texel_outputs(b, tex);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &program) == SGX535_FS_OK);
        for (uint32_t w = 0; w < 2u * program.instruction_count; w++)
            hash = (hash ^ program.words[w]) * 16777619u;
        CHECK(program.instruction_count == golden[k].instructions && hash == golden[k].hash);
        /* a power-of-two cube's chain whose read USE cannot make (a LOD of its own) is the
         * unit's read, word for word; an implicit or biased one is USE's (more words) */
        if (golden[k].dim != 3)
            continue;
        key.sampler[0].padded_cube = SGX535_FS_PADDED_POT_CHAIN;
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &program) == SGX535_FS_OK);
        hash = 2166136261u;
        for (uint32_t w = 0; w < 2u * program.instruction_count; w++)
            hash = (hash ^ program.words[w]) * 16777619u;
        CHECK(golden[k].comp != SGX535_FS_TEX_LOD
                  ? program.instruction_count > golden[k].instructions
                  : program.instruction_count == golden[k].instructions && hash == golden[k].hash);
    }
    free(b);
}

/* ---- a bilinear read of every result class ------------------------------------------------ */
/* The SMPs of a compiled program whose text holds FORM ("smp2d", "smp3d"). */
static unsigned smp_count(const struct sgx535_fs_program *p, const char *form)
{
    unsigned n = 0;
    for (uint32_t k = 0; k < p->instruction_count; k++) {
        char text[128];
        CHECK(sgx535_sim_text(p->words[2u * k], p->words[2u * k + 1u], text, sizeof(text)));
        n += strstr(text, form) != NULL;
    }
    return n;
}
static unsigned smp_reads(const struct sgx535_fs_program *p)
{
    return smp_count(p, "smp2d");
}

/* A chain's reference texel depends on both level and channel, so swapped planes
 * or levels cannot produce the expected decoded result. Values are exact halves. */
static float float_chain_channel(unsigned level, unsigned channel)
{
    return (float)(1u + level * 4u + channel) / 64.0f;
}
static uint32_t float_chain_read(void *data, unsigned level, unsigned plane, const float c[3],
                                 unsigned dim)
{
    const bool half = *(const bool *)data;
    (void)c, (void)dim;
    CHECK(level < 9 && plane < (half ? 2u : 4u));
    if (half)
        return half_bits(float_chain_channel(level, 2u * plane)) |
               half_bits(float_chain_channel(level, 2u * plane + 1u)) << 16;
    return sgx535_sim_bits(float_chain_channel(level, plane));
}
static void float_stride_levels(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program p;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned form = 0; form < 2; form++) {
        const bool half = form == 0;
        const unsigned planes = half ? 2u : 4u;
        struct sgx535_fs_key key = {0};
        key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
        key.sampler[0].result = half ? SGX535_FS_RESULT_F16X4 : SGX535_FS_RESULT_F32X4;
        key.sampler[0].stride_levels = 9;
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                       y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                       tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {x, y}));
        texel_outputs(b, tex);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK);
        CHECK(smp_reads(&p) == 9u * planes);
        unsigned words[9][4] = {{0}};
        for (unsigned c = 1; c < p.constant_count; c++) {
            const struct sgx535_fs_constant *k = &p.constant[c];
            if (k->kind == SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL) {
                const unsigned level = k->value >> 4 & 15u, plane = k->value >> 2 & 3u;
                CHECK(level < 9 && plane < planes && (k->value & 3u) < 3);
                words[level][plane] |= 1u << (k->value & 3u);
            }
        }
        for (unsigned k = 0; k < 9; k++)
            for (unsigned plane = 0; plane < planes; plane++)
                CHECK(words[k][plane] == 7);
        printf("stride RGBA%uF: %u SA, %u instructions, %u temps\n", half ? 16u : 32u,
               (unsigned)p.constant_count, (unsigned)p.instruction_count, (unsigned)p.temps);
        memcpy(code, p.words, 8u * p.instruction_count);
        code[2u * p.instruction_count] = 0;
        code[2u * p.instruction_count + 1u] = 0xf8040140u;
        for (unsigned level = 0; level < 9; level++) {
            static struct sgx535_sim sim;
            struct inputs input = {0};
            uint32_t reference[4];
            bool killed[4] = {false};
            memset(&sim, 0, sizeof(sim));
            sim.sample = float_chain_read;
            sim.sample_data = (void *)&half;
            for (unsigned c = 1; c < p.constant_count; c++) {
                const struct sgx535_fs_constant *k = &p.constant[c];
                sim.sa[c] = k->kind == SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL
                                ? 0x7e000000u | (k->value >> 4 & 15u) << 4 | (k->value & 12u)
                            : k->kind == SGX535_FS_CONSTANT_TEXSIZE ? sgx535_sim_bits(257.0f)
                                                                    : k->value;
            }
            for (unsigned q = 0; q < 4; q++) {
                const float step = ldexpf(1.0f, (int)level) / 257.0f;
                input.varying[q][0][0] = (float)(q & 1u) * step;
                input.varying[q][0][1] = (float)(q >> 1) * step;
                sim.pixel[q].pa[p.iteration[0].pa] = sgx535_sim_bits((float)(q & 1u) * step);
                sim.pixel[q].pa[p.iteration[0].pa + 1u] = sgx535_sim_bits((float)(q >> 1) * step);
            }
            texture_key = &key;
            CHECK(interpret(b->ir, b->n, &input, reference, killed));
            CHECK(sgx535_sim_run(&sim, code, p.instruction_count + 1u));
            for (unsigned q = 0; q < 4; q++) {
                uint32_t packed = 0;
                for (unsigned c = 0; c < 4; c++) {
                    const float got = sgx535_sim_f32(sim.pixel[q].r[p.color[c].number]);
                    CHECK(got == float_chain_channel(level, c));
                    packed |= (uint32_t)lrintf(got * 255.0f) << (8u * (unsigned)"\2\1\0\3"[c]);
                }
                CHECK(packed == reference[q] && !killed[q]);
            }
        }
        /* Larger F32 chains must fail at the constant budget, before submission. */
        if (!half) {
            key.sampler[0].stride_levels = 12;
            CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_ERR_LIMIT);
            CHECK(p.reason && !strcmp(p.reason, "constants"));
        }
    }
    free(b);
}

/* texture2D(s, uv, bias) on a stride chain: GL's level is that of lambda plus the bias, so a bias
 * moves the read by whole levels (and a quarter level past the rounding point, by one more);
 * the level a footprint of 2^LEVEL texels and the bias choose, against the reference. */
static void float_stride_levels_bias(void)
{
    static const float biases[] = {1.0f, -2.0f, 0.75f, -0.25f, 3.0f};
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program p;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    const bool half = false;
    struct sgx535_fs_key key = {0};
    CHECK(b != NULL);
    if (!b)
        return;
    key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
    key.sampler[0].result = SGX535_FS_RESULT_F32X4;
    key.sampler[0].stride_levels = 9;
    const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                   y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                   bias = add(b, I(.op = SGX535_FS_UNIFORM)),
                   tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .comp = SGX535_FS_TEX_BIAS,
                                  .src = {x, y, bias}));
    texel_outputs(b, tex);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK);
    memcpy(code, p.words, 8u * p.instruction_count);
    code[2u * p.instruction_count] = 0;
    code[2u * p.instruction_count + 1u] = 0xf8040140u;
    for (unsigned n = 0; n < sizeof(biases) / sizeof(biases[0]); n++)
        for (unsigned level = 0; level < 9; level++) {
            static struct sgx535_sim sim;
            struct inputs input = {0};
            uint32_t reference[4];
            bool killed[4] = {false};
            const float chosen = fminf(8.0f, fmaxf(0.0f, ceilf((float)level + biases[n] - 0.5f)));
            input.uniform[0] = sgx535_sim_bits(biases[n]);
            memset(&sim, 0, sizeof(sim));
            sim.sample = float_chain_read;
            sim.sample_data = (void *)&half;
            for (unsigned c = 1; c < p.constant_count; c++) {
                const struct sgx535_fs_constant *k = &p.constant[c];
                sim.sa[c] = k->kind == SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL
                                ? 0x7e000000u | (k->value >> 4 & 15u) << 4 | (k->value & 12u)
                            : k->kind == SGX535_FS_CONSTANT_TEXSIZE ? sgx535_sim_bits(257.0f)
                            : k->kind == SGX535_FS_CONSTANT_UNIFORM ? input.uniform[k->value]
                                                                    : k->value;
            }
            for (unsigned q = 0; q < 4; q++) {
                const float step = ldexpf(1.0f, (int)level) / 257.0f;
                input.varying[q][0][0] = (float)(q & 1u) * step;
                input.varying[q][0][1] = (float)(q >> 1) * step;
                sim.pixel[q].pa[p.iteration[0].pa] = sgx535_sim_bits((float)(q & 1u) * step);
                sim.pixel[q].pa[p.iteration[0].pa + 1u] = sgx535_sim_bits((float)(q >> 1) * step);
            }
            texture_key = &key;
            CHECK(interpret(b->ir, b->n, &input, reference, killed));
            CHECK(sgx535_sim_run(&sim, code, p.instruction_count + 1u));
            for (unsigned q = 0; q < 4; q++) {
                uint32_t packed = 0;
                for (unsigned c = 0; c < 4; c++) {
                    const float got = sgx535_sim_f32(sim.pixel[q].r[p.color[c].number]);
                    CHECK(got == float_chain_channel((unsigned)chosen, c));
                    packed |= (uint32_t)lrintf(got * 255.0f) << (8u * (unsigned)"\2\1\0\3"[c]);
                }
                CHECK(packed == reference[q] && !killed[q]);
            }
        }
    free(b);
}

/* The bilinear (DIM 2) or trilinear (3) read of sampler 3 with K values held live across it (each
 * the varying's S times a uniform, summed into the first channel after the read): compiled, not
 * run. Returns the status; BODY holds the program or the reason. */
static enum sgx535_fs_status read_over_live(struct builder *b, const struct sgx535_fs_key *key,
                                            unsigned dim, unsigned live, uint16_t *tex)
{
    uint16_t held[64], sum, x, y, r = 0;
    b->n = 0;
    x = add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = 0));
    y = add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = 1));
    if (dim == 3)
        r = add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = 2));
    for (unsigned k = 0; k < live; k++)
        held[k] =
            op2(b, SGX535_FS_MUL, x, add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)k)));
    *tex = add(b, I(.op = SGX535_FS_TEX, .index = 3, .dim = (uint8_t)dim, .src = {x, y, r}));
    sum = add(b, I(.op = SGX535_FS_TEXC, .comp = 0, .src = {*tex}));
    for (unsigned k = 0; k < live; k++)
        sum = op2(b, SGX535_FS_ADD, sum, held[k]);
    outputs(b, sum, add(b, I(.op = SGX535_FS_TEXC, .comp = 1, .src = {*tex})),
            add(b, I(.op = SGX535_FS_TEXC, .comp = 2, .src = {*tex})),
            add(b, I(.op = SGX535_FS_TEXC, .comp = 3, .src = {*tex})));
    sgx535_fs_no_spill = true; /* the registers the form leaves, not the spill's */
    const enum sgx535_fs_status status = sgx535_fs_compile(b->ir, b->n, key, &body);
    sgx535_fs_no_spill = false;
    return status;
}

/* RGBA16F (two planes) and RGBA32F (four) filtered bilinearly in USE, in every wrap pair of
 * the sweep: each tap reads one SMP per plane (4 x planes in all), the interpreter's bytes
 * and the model's agree, and a one-plane read of the same wraps is the reference for the
 * cost: a wait and a read per extra plane and tap, 4 x planes tap temporaries. A program that
 * does not fit its temporaries fails by that name at the read, a plane's span sooner. */
static void float_linear_in_use(void)
{
    static const struct {
        uint8_t result;
        unsigned planes;
        const char *name;
    } classes[] = {{SGX535_FS_RESULT_U8X4, 1, "RGBA8"},
                   {SGX535_FS_RESULT_F16X4, 2, "RGBA16F"},
                   {SGX535_FS_RESULT_F32X4, 4, "RGBA32F"}};
    struct builder *b = calloc(1, sizeof(*b));
    unsigned seed = 7, reference[SGX535_FS_WRAP_CLAMP + 1][SGX535_FS_WRAP_CLAMP + 1] = {{0}};
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned c = 0; c < 3; c++) {
        unsigned count[2][2] = {{~0u, 0}, {~0u, 0}}, temps[2][2] = {{~0u, 0}, {~0u, 0}};
        for (unsigned s = 0; s <= SGX535_FS_WRAP_CLAMP; s++)
            for (unsigned u = 0; u <= SGX535_FS_WRAP_CLAMP; u++) {
                struct sgx535_fs_key key = key4();
                const bool bordered = s >= SGX535_FS_WRAP_BORDER || u >= SGX535_FS_WRAP_BORDER;
                char name[64];
                key.sampler[3].result = classes[c].result;
                key.sampler[3].linear = 1;
                key.sampler[3].wrap[0] = (uint8_t)s, key.sampler[3].wrap[1] = (uint8_t)u;
                wrap_read(b);
                snprintf(name, sizeof(name), "linear-%s-%u-%u", classes[c].name, s, u);
                CHECK(run(name, b->ir, b->n, &key, 8, &seed));
                CHECK(smp_reads(&body) == 4u * classes[c].planes);
                if (!c)
                    reference[s][u] = body.instruction_count;
                /* a read per extra plane and tap, and a wait per seven reads in flight */
                CHECK(body.instruction_count == reference[s][u] + 4u * (classes[c].planes - 1u) +
                                                    (4u * classes[c].planes - 1u) / 7u);
                count[bordered][0] = body.instruction_count < count[bordered][0]
                                         ? body.instruction_count
                                         : count[bordered][0];
                count[bordered][1] = body.instruction_count > count[bordered][1]
                                         ? body.instruction_count
                                         : count[bordered][1];
                temps[bordered][0] =
                    body.temps < temps[bordered][0] ? body.temps : temps[bordered][0];
                temps[bordered][1] =
                    body.temps > temps[bordered][1] ? body.temps : temps[bordered][1];
            }
        if (!dump)
            printf("bilinear %s: %u..%u instructions and %u..%u temporaries, bordered %u..%u and "
                   "%u..%u\n",
                   classes[c].name, count[0][0], count[0][1], temps[0][0], temps[0][1], count[1][0],
                   count[1][1], temps[1][0], temps[1][1]);
    }
    /* the live values a read leaves room for: the first count that fails, per class and form */
    unsigned room[3][2];
    for (unsigned c = 0; c < 3; c++)
        for (unsigned bordered = 0; bordered < 2; bordered++) {
            struct sgx535_fs_key key = key4();
            uint16_t tex;
            unsigned live = 0;
            key.sampler[3].result = classes[c].result;
            key.sampler[3].linear = 1;
            key.sampler[3].wrap[0] = key.sampler[3].wrap[1] =
                bordered ? SGX535_FS_WRAP_BORDER : SGX535_FS_WRAP_REPEAT;
            while (live < 64 && read_over_live(b, &key, 2, live, &tex) == SGX535_FS_OK)
                live++;
            /* a clean refusal of the read: its temporaries, at the TEX */
            CHECK(live < 64 && read_over_live(b, &key, 2, live, &tex) == SGX535_FS_ERR_LIMIT &&
                  body.reason && !strcmp(body.reason, "temporaries") && body.failed_at == tex);
            room[c][bordered] = live;
        }
    for (unsigned bordered = 0; bordered < 2; bordered++)
        CHECK(room[0][bordered] == room[1][bordered] + 4u &&
              room[1][bordered] == room[2][bordered] + 8u);
    free(b);
}

/* One level under two filters: every result class, wrap pair, order of the filters and level
 * operand, with the LOD on either side of GL's threshold. The read is the bilinear one's four taps,
 * and its LOD adds the same words whatever the class and the wraps. */
static void mixed_filters_in_use(unsigned *seed)
{
    static const uint8_t results[] = {SGX535_FS_RESULT_U8X4,  SGX535_FS_RESULT_U8,
                                      SGX535_FS_RESULT_U88,   SGX535_FS_RESULT_F16X4,
                                      SGX535_FS_RESULT_F32X4, SGX535_FS_RESULT_U16X4,
                                      SGX535_FS_RESULT_D24S8};
    static const float lods[4][4] = {{0.0f, -1000.0f, 1000.0f, 3.875f},
                                     {0.0f, 0.75f, 1000.0f, 3.875f},
                                     {0.0f, -1000.0f, -0.25f, 3.875f},
                                     {-5.0f, 0.25f, 0.25f, 3.875f}};
    struct builder *b = calloc(1, sizeof(*b));
    unsigned most = 0;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned c = 0; c < sizeof(results); c++)
        for (unsigned form = 0; form < 25u * 3u * 4u; form++) {
            const unsigned comp = form / 25u % 3u, order = form / 75u;
            struct sgx535_fs_key key = key4(), equal;
            struct sgx535_fs_sampler *s = &key.sampler[3];
            char name[64];
            s->result = results[c]; /* an sRGB view's storage is U8X4 */
            if (s->result == SGX535_FS_RESULT_U16X4)
                s->decode = SGX535_FS_DECODE_ALWAYS, s->decode_linear = 1;
            s->linear = 1;
            s->wrap[0] = (uint8_t)(form % 5u), s->wrap[1] = (uint8_t)(form / 5u % 5u);
            equal = key;
            s->depth_levels = 1, s->depth_mip = (uint8_t)(order >> 1);
            s->depth_min_linear = order & 1u, s->depth_mag_linear = !(order & 1u);
            for (unsigned l = 0; l < 4; l++) {
                memcpy(mixed_lod, lods[l], sizeof(mixed_lod));
                wrap_read(b);
                if (comp) {
                    b->ir[2].comp = (uint8_t)comp;
                    b->ir[2].src[2] = b->ir[2].src[0];
                }
                snprintf(name, sizeof(name), "mixed-%u-%u-%u", c, form, l);
                CHECK(run(name, b->ir, b->n, &key, 4, seed));
            }
            const unsigned with = body.instruction_count;
            CHECK(sgx535_fs_compile(b->ir, b->n, &equal, &body) == SGX535_FS_OK);
            most = with - body.instruction_count > most ? with - body.instruction_count : most;
        }
    if (!dump)
        printf("two filters on one level: at most %u instructions more than the bilinear read\n",
               most);
    free(b);
}

/* The words of every one-plane bilinear read are pinned by FNV digests of each compiled
 * program's words, constants and temporaries: the wrap sweep per result class, the same reads
 * decoded from sRGB storage, and the LOD-selecting form. */
static uint32_t digest(uint32_t h, enum sgx535_fs_status status, const struct sgx535_fs_program *p)
{
    h = (h ^ (uint32_t)status) * 16777619u;
    if (status != SGX535_FS_OK)
        return h;
    for (uint32_t k = 0; k < 2u * p->instruction_count; k++)
        h = (h ^ p->words[k]) * 16777619u;
    for (uint32_t k = 0; k < p->constant_count; k++)
        h = ((h ^ p->constant[k].kind) * 16777619u ^ p->constant[k].value) * 16777619u;
    return (h ^ p->temps) * 16777619u;
}
/* The digest of the wrap sweep's 25 programs on a sampler of RESULT, from sRGB storage when
 * DECODED. */
static uint32_t sweep_digest(struct builder *b, uint8_t result, bool decoded)
{
    uint32_t h = 2166136261u;
    for (unsigned s = 0; s <= SGX535_FS_WRAP_CLAMP; s++)
        for (unsigned u = 0; u <= SGX535_FS_WRAP_CLAMP; u++) {
            struct sgx535_fs_key key = key4();
            key.sampler[3].linear = 1;
            key.sampler[3].wrap[0] = (uint8_t)s, key.sampler[3].wrap[1] = (uint8_t)u;
            key.sampler[3].result = result;
            if (decoded)
                key.sampler[3].storage = SGX535_FS_RESULT_U8X4,
                key.sampler[3].decode = SGX535_FS_DECODE_ALWAYS, key.sampler[3].decode_linear = 1;
            wrap_read(b);
            h = digest(h, sgx535_fs_compile(b->ir, b->n, &key, &body), &body);
        }
    return h;
}
static void one_plane_linear_words(void)
{
    static const uint8_t results[] = {SGX535_FS_RESULT_U8X4, SGX535_FS_RESULT_U8,
                                      SGX535_FS_RESULT_U88,  SGX535_FS_RESULT_U16,
                                      SGX535_FS_RESULT_F32,  SGX535_FS_RESULT_D24S8};
    /* per result class, the decoded form of U16X4's storage, the LOD-selecting form; the last two
     * decode sRGB in USE and end each channel in one predicated move */
    static const uint32_t golden[sizeof(results) + 2u] = {0x7a1a36eeu, 0x8e5a41ceu, 0xb31fe0eeu,
                                                          0xbbded1ceu, 0x8c7b0b6eu, 0x0788b3c1u,
                                                          0xca4eb34bu, 0xbf5930dfu};
    struct builder *b = calloc(1, sizeof(*b));
    uint32_t lod = 2166136261u;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned c = 0; c < sizeof(results); c++)
        CHECK(sweep_digest(b, results[c], false) == golden[c]);
    CHECK(sweep_digest(b, SGX535_FS_RESULT_U16X4, true) == golden[sizeof(results)]);
    for (unsigned computed = 0; computed < 2; computed++) {
        struct sgx535_fs_key key = {0};
        uint16_t x, y, tex;
        key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
        key.sampler[0].result = SGX535_FS_RESULT_U16X4;
        key.sampler[0].storage = SGX535_FS_RESULT_U8X4;
        key.sampler[0].decode = SGX535_FS_DECODE_ALWAYS;
        key.sampler[0].decode_linear = key.sampler[0].lod_select = 1;
        b->n = 0;
        x = add(b, I(.op = SGX535_FS_INPUT));
        y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
        tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2,
                       .src = {computed ? op2(b, SGX535_FS_MUL, x, constf(b, 1.0f)) : x, y}));
        x = add(b, I(.op = SGX535_FS_TEXC, .src = {tex}));
        outputs(b, x, x, x, x);
        lod = digest(lod, sgx535_fs_compile(b->ir, b->n, &key, &body), &body);
    }
    CHECK(lod == golden[sizeof(results) + 1u]);
    free(b);
}

/* The independent decoder identifies the selected TEMP state source. The sample
 * oracle checks all three copied words and the selected dimensions at each tap. */
struct depth_chain_oracle {
    struct sgx535_sim *sim;
    unsigned state, width, height;
};
static uint32_t depth_chain_texel(unsigned level, unsigned x, unsigned y)
{
    return (0x103ffu + level * 0x112233u + (x & 1u) * 0x24567u + (y & 1u) * 0x39123u) & 0xffffffu;
}
static uint32_t depth_chain_sample(void *data, unsigned level, unsigned plane, const float c[3],
                                   unsigned dim)
{
    struct depth_chain_oracle *o = data;
    const unsigned w = o->width >> level ? o->width >> level : 1u,
                   h = o->height >> level ? o->height >> level : 1u;
    const uint32_t *r = o->state == ~0u ? NULL : o->sim->pixel[o->sim->smp_pixel].r + o->state;
    CHECK(!plane && dim == 2 && o->sim->smp_lodm == 2 && o->sim->smp_lod == 0);
    if (o->state != ~0u) { /* a chain's words, in temporaries; one level's are the sampler's */
        CHECK(r[1] == (0x23450000u | level) && r[2] == (0x45670000u | level));
        CHECK(r[3] == sgx535_sim_bits((float)w) && r[4] == sgx535_sim_bits((float)h));
    }
    const unsigned x = (unsigned)fminf((float)(w - 1u), fmaxf(0, floorf(c[0] * (float)w))),
                   y = (unsigned)fminf((float)(h - 1u), fmaxf(0, floorf(c[1] * (float)h)));
    return depth_chain_texel(level, x, y);
}
/* A depth chain's read: per tap its depth, or for FUNC below 8 GL's function of the clamped REF; a
 * tap outside its level has the border's depth under WRAP CLAMP_TO_BORDER, and under GL_CLAMP where
 * the filter is linear, the edge's otherwise. */
#define DEPTH_CHAIN_BORDER .05f
struct depth_chain_read {
    unsigned func;
    float ref;
    uint8_t wrap;
};
static const struct depth_chain_read plain_depth = {8, 0, SGX535_FS_WRAP_HW};
static float depth_chain_reference(unsigned level, unsigned width, unsigned height, float u,
                                   float v, bool linear, const struct depth_chain_read *read)
{
    const bool clamp = read->wrap == SGX535_FS_WRAP_CLAMP;
    if (clamp)
        u = fminf(1, fmaxf(0, u)), v = fminf(1, fmaxf(0, v));
    const unsigned w = width >> level ? width >> level : 1u,
                   h = height >> level ? height >> level : 1u;
    const float x = u * (float)w - (linear ? .5f : 0), y = v * (float)h - (linear ? .5f : 0),
                fx = linear ? x - floorf(x) : 0, fy = linear ? y - floorf(y) : 0;
    float rows[2];
    for (unsigned row = 0; row < 2; row++) {
        float taps[2];
        for (unsigned col = 0; col < 2; col++) {
            const float at[2] = {floorf(x) + (float)col, floorf(y) + (float)row};
            const unsigned tx = (unsigned)fminf((float)(w - 1u), fmaxf(0, at[0])),
                           ty = (unsigned)fminf((float)(h - 1u), fmaxf(0, at[1]));
            const bool outside = at[0] < 0 || at[0] >= (float)w || at[1] < 0 || at[1] >= (float)h;
            taps[col] = (float)depth_chain_texel(level, tx, ty) / 16777215.0f;
            if (outside && (read->wrap == SGX535_FS_WRAP_BORDER || (clamp && linear)))
                taps[col] = DEPTH_CHAIN_BORDER;
            if (read->func < 8)
                taps[col] = shadow_test(read->func, read->ref, taps[col]);
        }
        rows[row] = taps[0] + (taps[1] - taps[0]) * fx;
    }
    return rows[0] + (rows[1] - rows[0]) * fy;
}

/* The first temporary of the words that the reads take, ~0 where they are the sampler's (ONE). */
static unsigned depth_chain_state(const struct sgx535_fs_program *p, unsigned reads_expected,
                                  bool one)
{
    unsigned reads = 0, state = one ? ~0u : 0;
    for (unsigned k = 0; k < p->instruction_count; k++)
        if (p->words[k * 2u + 1u] >> 27 == 28) {
            const struct operand operand = src1(p->words[k * 2u], p->words[k * 2u + 1u]);
            CHECK(one ? operand.kind != K_R
                      : operand.kind == K_R && (!reads || state == operand.number));
            state = one ? ~0u : operand.number;
            reads++;
        }
    CHECK(reads == reads_expected);
    return state;
}

/* View-relative constants; the sample markers identify the absolute source level. */
static void depth_chain_constants(struct sgx535_sim *sim, const struct sgx535_fs_program *p,
                                  unsigned width, unsigned height, unsigned first, float uniform,
                                  const float lod[4])
{
    const unsigned size[2] = {width, height};
    for (unsigned k = 1; k < p->constant_count; k++) {
        const struct sgx535_fs_constant *cst = &p->constant[k];
        const unsigned level = cst->value >> 4 & 15u, word = cst->value & 3u;
        switch (cst->kind) {
        case SGX535_FS_CONSTANT_UNIFORM:
            sim->sa[k] = sgx535_sim_bits(uniform);
            break;
        case SGX535_FS_CONSTANT_TEXTURE:
            sim->sa[k] = 0x7e000000u | first << 4;
            break;
        case SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL:
            sim->sa[k] = word == 0   ? 0x7e000000u | (first + level) << 4
                         : word == 1 ? 0x23450000u | (first + level)
                                     : 0x45670000u | (first + level);
            break;
        case SGX535_FS_CONSTANT_TEXSIZE:
            sim->sa[k] = sgx535_sim_bits((float)size[cst->value & 1u]);
            break;
        case SGX535_FS_CONSTANT_LEVEL_SIZE: {
            const unsigned n = size[cst->value & 1u] >> (cst->value >> 1 & 127u);
            sim->sa[k] = sgx535_sim_bits((float)(n ? n : 1u));
            break;
        }
        case SGX535_FS_CONSTANT_LOD:
            sim->sa[k] = sgx535_sim_bits(lod[cst->value & 3u]);
            break;
        case SGX535_FS_CONSTANT_BORDER:
            sim->sa[k] = sgx535_sim_bits(DEPTH_CHAIN_BORDER);
            break;
        default:
            sim->sa[k] = cst->value;
            break;
        }
    }
}

/* Fixed outcomes from GL 2.1 3.19/3.8.9 and ARB_shader_texture_lod 8.7,
 * independent of the emitter's cutoff and bias expressions. Distinct varying
 * texels distinguish a base-level bilinear read from a nearest mip blend. Each case reads
 * depth and GL's eight compares of it, the reference between level A's texels, inside under
 * CLAMP_TO_EDGE and across both corners under CLAMP_TO_BORDER and GL_CLAMP. */
static void depth_contract_cases(void)
{
    enum { ONE = 255 };
    static const struct {
        uint8_t mode, mip, first, min_linear, mag_linear; /* first ONE: level 0 alone */
        float lod, sampler_bias, shader_bias;
        uint8_t a, b, linear;
        float fraction;
    } cases[] = {
        {SGX535_FS_TEX_LOD, 2, 0, 0, 1, .25f, 0, 0, 0, 0, 1, 0},
        {SGX535_FS_TEX_LOD, 2, 0, 0, 1, .5f, 0, 0, 0, 0, 1, 0},
        {SGX535_FS_TEX_LOD, 2, 0, 0, 1, .5001f, 0, 0, 0, 1, 0, .5001f},
        {SGX535_FS_TEX_LOD, 1, 0, 0, 1, .25f, 0, 0, 0, 0, 1, 0},
        {SGX535_FS_TEX_LOD, 1, 0, 0, 1, .5f, 0, 0, 0, 0, 1, 0},
        {SGX535_FS_TEX_LOD, 1, 0, 0, 1, .5001f, 0, 0, 1, 1, 0, 0},
        {SGX535_FS_TEX_LOD, 2, 3, 0, 1, .25f, 0, 0, 3, 3, 1, 0},
        {SGX535_FS_TEX_LOD, 2, 3, 0, 1, .5f, 0, 0, 3, 3, 1, 0},
        {SGX535_FS_TEX_LOD, 2, 3, 0, 1, .5001f, 0, 0, 3, 4, 0, .5001f},
        /* Bias cap is 3.875. Saturation and cancellation need the full sum. */
        {SGX535_FS_TEX_BIAS, 1, 0, 0, 0, 0, 3, 3, 4, 4, 0, 0},
        {SGX535_FS_TEX_BIAS, 2, 0, 0, 0, 0, 3, 3, 3, 4, 0, .875f},
        {SGX535_FS_TEX_BIAS, 1, 0, 0, 0, 0, 8, -6, 2, 2, 0, 0},
        {SGX535_FS_TEX_BIAS, 1, 0, 0, 0, 0, -8, 10, 2, 2, 0, 0},
        {SGX535_FS_TEX_LOD, 1, 0, 0, 0, 1, 1, 0, 2, 2, 0, 0},
        {SGX535_FS_TEX_LOD, 1, 0, 0, 0, 3, -1, 0, 2, 2, 0, 0},
        {SGX535_FS_TEX_LOD, 2, 3, 0, 0, 1, .25f, 0, 4, 5, 0, .25f},
        {SGX535_FS_TEX_LOD, 2, 0, 0, 0, 1, 8, 0, 4, 5, 0, .875f},
        {SGX535_FS_TEX_LOD, 2, 0, 0, 0, 5, -8, 0, 1, 2, 0, .125f},
        {SGX535_FS_TEX_LOD, 2, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0},
        {SGX535_FS_TEX_LOD, 2, 0, 1, 0, 1.25f, 0, 0, 1, 2, 1, .25f},
        /* one level: the LOD chooses the filter */
        {SGX535_FS_TEX_LOD, 0, ONE, 0, 1, 0, 0, 0, 0, 0, 1, 0},
        {SGX535_FS_TEX_LOD, 0, ONE, 0, 1, .25f, 0, 0, 0, 0, 0, 0},
        {SGX535_FS_TEX_LOD, 1, ONE, 0, 1, .5f, 0, 0, 0, 0, 1, 0},
        {SGX535_FS_TEX_LOD, 1, ONE, 0, 1, .5001f, 0, 0, 0, 0, 0, 0},
        {SGX535_FS_TEX_LOD, 0, ONE, 1, 0, 0, 0, 0, 0, 0, 0, 0},
        {SGX535_FS_TEX_LOD, 0, ONE, 1, 0, 3, 0, 0, 0, 0, 1, 0},
    };
    static const struct {
        uint8_t wrap;
        float corner[2];
    } places[] = {{SGX535_FS_WRAP_HW, {.3125f, .4375f}},
                  {SGX535_FS_WRAP_BORDER, {-.001f, -.001f}},
                  {SGX535_FS_WRAP_BORDER, {.999f, .999f}},
                  {SGX535_FS_WRAP_CLAMP, {-.001f, -.001f}},
                  {SGX535_FS_WRAP_CLAMP, {.999f, .999f}}};
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program p;
    static struct sgx535_sim sim;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned test = 0; test < sizeof(cases) / sizeof(cases[0]); test++)
        for (unsigned form = 0; form < 9u * (sizeof(places) / sizeof(places[0])); form++) {
            const struct depth_chain_read read = {form % 9u,
                                                  (float)(depth_chain_texel(cases[test].a, 0, 0) +
                                                          depth_chain_texel(cases[test].a, 1, 1)) /
                                                      33554430.0f,
                                                  places[form / 9u].wrap};
            const float *corner = places[form / 9u].corner;
            const bool compared = read.func < 8, one = cases[test].first == ONE;
            const unsigned first = one ? 0 : cases[test].first, width = 64u >> first,
                           height = 32u >> first;
            struct sgx535_fs_key key = {0};
            key.varying[0].components = 2;
            key.sampler[0] =
                (struct sgx535_fs_sampler){.linear = 1,
                                           .result = SGX535_FS_RESULT_D24S8,
                                           .depth_levels = one ? 1u : (uint8_t)(7u - first),
                                           .depth_mip = cases[test].mip,
                                           .depth_min_linear = cases[test].min_linear,
                                           .depth_mag_linear = cases[test].mag_linear,
                                           .compare = (uint8_t)(compared ? read.func + 1u : 0u)};
            /* GL_CLAMP is the edge's where both filters are nearest */
            key.sampler[0].wrap[0] = key.sampler[0].wrap[1] = read.wrap == SGX535_FS_WRAP_CLAMP &&
                                                                      !cases[test].min_linear &&
                                                                      !cases[test].mag_linear
                                                                  ? SGX535_FS_WRAP_HW
                                                                  : read.wrap;
            b->n = 0;
            const uint16_t u = add(b, I(.op = SGX535_FS_INPUT)),
                           v = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                           lod = add(b, I(.op = SGX535_FS_UNIFORM)),
                           ref = add(b, I(.op = SGX535_FS_CONST, .imm = sgx535_sim_bits(read.ref))),
                           tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .comp = cases[test].mode,
                                          .imm = compared, .src = {u, v, lod, ref})),
                           c = add(b, I(.op = SGX535_FS_TEXC, .src = {tex}));
            outputs(b, c, c, c, c);
            CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK);
            const unsigned state =
                depth_chain_state(&p, cases[test].mip == 2 && !one ? 8u : 4u, one);
            memcpy(code, p.words, p.instruction_count * 8u);
            code[p.instruction_count * 2u] = 0;
            code[p.instruction_count * 2u + 1u] = 0xf8040140u;
            memset(&sim, 0, sizeof(sim));
            struct depth_chain_oracle oracle = {&sim, state, 64, 32};
            sim.sample = depth_chain_sample;
            sim.sample_data = &oracle;
            const float controls[4] = {cases[test].sampler_bias, -1000, 1000, 3.875f};
            depth_chain_constants(&sim, &p, width, height, first,
                                  cases[test].mode == SGX535_FS_TEX_BIAS ? cases[test].shader_bias
                                                                         : cases[test].lod,
                                  controls);
            for (unsigned pixel = 0; pixel < 4; pixel++) {
                sim.pixel[pixel].pa[p.iteration[0].pa] =
                    sgx535_sim_bits(corner[0] + (float)(pixel & 1u) / (float)width);
                sim.pixel[pixel].pa[p.iteration[0].pa + 1u] =
                    sgx535_sim_bits(corner[1] + (float)(pixel >> 1) / (float)height);
            }
            CHECK(sgx535_sim_run(&sim, code, p.instruction_count + 1u));
            for (unsigned pixel = 0; pixel < 4; pixel++) {
                const float sample_u = sgx535_sim_f32(sim.pixel[pixel].pa[p.iteration[0].pa]),
                            sample_v = sgx535_sim_f32(sim.pixel[pixel].pa[p.iteration[0].pa + 1u]),
                            a = depth_chain_reference(cases[test].a, 64, 32, sample_u, sample_v,
                                                      cases[test].linear, &read),
                            z = depth_chain_reference(cases[test].b, 64, 32, sample_u, sample_v,
                                                      cases[test].linear, &read),
                            want = a + (z - a) * cases[test].fraction,
                            got = sgx535_sim_f32(sim.pixel[pixel].r[p.color[0].number]);
                if (fabsf(got - want) >= .00001f)
                    fprintf(stderr, "depth contract case %u form %u pixel %u got=%g want=%g\n",
                            test, form, pixel, (double)got, (double)want);
                CHECK(fabsf(got - want) < .00001f);
            }
            /* a quad with one valid pixel, the others' registers stale: the same value */
            const uint32_t whole = sim.pixel[0].r[p.color[0].number];
            for (unsigned pixel = 0; pixel < 4; pixel++) {
                sim.invalid[pixel] = pixel != 0;
                memset(sim.pixel[pixel].r, 0xff, sizeof(sim.pixel[pixel].r));
            }
            CHECK(sgx535_sim_run(&sim, code, p.instruction_count + 1u));
            CHECK(sim.pixel[0].r[p.color[0].number] == whole);
        }
    free(b);
}

/* F32 reference inputs exercise the LOD passed to the hardware sample; the
 * callback does not claim to model SGX texture filtering. */
struct color_clamp_oracle {
    struct sgx535_sim *sim;
    float expected;
    unsigned calls;
};
static uint32_t color_clamp_sample(void *data, unsigned level, unsigned plane, const float c[3],
                                   unsigned dim)
{
    struct color_clamp_oracle *o = data;
    (void)level;
    (void)c;
    CHECK(plane == 0 && dim == 2 && o->sim->smp_lodm == 2);
    CHECK(fabsf(o->sim->smp_lod - o->expected) < .0001f);
    o->calls++;
    return 0xff336699u;
}
/* read_over_live's cube read, implicit or by COMP with the x coordinate as its shader bias */
static enum sgx535_fs_status cube_read_over_live(struct builder *b, const struct sgx535_fs_key *key,
                                                 unsigned live, unsigned comp, uint16_t *tex)
{
    const enum sgx535_fs_status z = read_over_live(b, key, 3, live, tex);
    if (comp == SGX535_FS_TEX_IMPLICIT)
        return z;
    b->ir[*tex].comp = (uint8_t)comp;
    b->ir[*tex].src[3] = b->ir[*tex].src[0];
    sgx535_fs_no_spill = true; /* the registers the form leaves, not the spill's */
    const enum sgx535_fs_status status = sgx535_fs_compile(b->ir, b->n, key, &body);
    sgx535_fs_no_spill = false;
    return status;
}

/* A power-of-two cube chain's USE read under pressure, implicit and biased: where the unit's read
 * of the same program fits and links (a constant-colour blend epilogue), the POT_CHAIN key
 * compiles and links too, and where the USE read does not fit or leaves no headroom the program
 * is the unit's read word for word, not a refused draw. */
static void pot_chain_pressure(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program unit;
    static struct sgx535_fs_variant v;
    const struct sgx535_fs_epilogue_key ep = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                              .colormask = 15,
                                              .stencil_pt = 1,
                                              .two_face = 1,
                                              .blend = 1,
                                              .rgb_src = SGX535_FS_CONSTANT_COLOR,
                                              .rgb_dst = SGX535_FS_ONE_MINUS_CONSTANT_COLOR,
                                              .alpha_src = SGX535_FS_ONE,
                                              .alpha_dst = SGX535_FS_ZERO};
    unsigned checked = 0, fallbacks[2] = {0, 0};
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned k = 0; k < 2u * 61u; k++) {
        const unsigned comp = k / 61u, n = k % 61u;
        struct sgx535_fs_key key = key4();
        uint16_t tex;
        if (cube_read_over_live(b, &key, n, comp, &tex) != SGX535_FS_OK)
            continue;
        unit = body;
        key.sampler[3].padded_cube = SGX535_FS_PADDED_POT_CHAIN;
        key.sampler[3].padded_levels = SGX535_FS_MAX_CUBE_LEVELS;
        enum sgx535_fs_status z = cube_read_over_live(b, &key, n, comp, &tex);
        checked++;
        CHECK(z == SGX535_FS_OK);
        if (z == SGX535_FS_OK && sgx535_fs_link(&unit, &ep, &v) == SGX535_FS_OK)
            CHECK(sgx535_fs_link(&body, &ep, &v) == SGX535_FS_OK);
        if (z == SGX535_FS_OK && body.instruction_count == unit.instruction_count &&
            !memcmp(body.words, unit.words, unit.instruction_count * 8u))
            fallbacks[comp]++;
    }
    CHECK(checked && fallbacks[0] && fallbacks[1]);
    printf("POT cube chain pressure: %u unit-fit cases, %u + %u (biased) unit-read fallbacks\n",
           checked, fallbacks[0], fallbacks[1]);
    free(b);
}

/* A POT_CHAIN read whose level USE cannot make is the unit's read word for word, never a refused
 * draw: in control flow, implicit and biased, and by a LOD of its own. */
static void pot_chain_unit_reads(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program unit, chain;
    unsigned compiled = 0, compared = 0;
    CHECK(b != NULL);
    for (unsigned comp = 0; b && comp < 3; comp++) {
        const bool flow = comp != SGX535_FS_TEX_LOD;
        struct sgx535_fs_key key = {0};
        uint16_t in[4], tex;
        b->n = 0;
        for (unsigned j = 0; j < 4; j++)
            in[j] = add(b, I(.op = SGX535_FS_INPUT, .comp = (uint8_t)j));
        key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 4, 0};
        if (flow) {
            for (unsigned j = 0; j < 4; j++)
                add(b, I(.op = SGX535_FS_STORE, .index = (uint16_t)j, .src = {constf(b, 0.0f)}));
            add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, in[0], constf(b, 0.0f))}));
        }
        tex = add(b, I(.op = SGX535_FS_TEX, .dim = 3, .comp = (uint8_t)comp,
                       .src = {in[0], in[1], in[2], in[3]}));
        for (unsigned j = 0; j < 4; j++)
            in[j] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)j, .src = {tex}));
        if (flow) {
            for (unsigned j = 0; j < 4; j++)
                add(b, I(.op = SGX535_FS_STORE, .index = (uint16_t)j, .src = {in[j]}));
            add(b, I(.op = SGX535_FS_ENDIF));
            for (unsigned j = 0; j < 4; j++)
                in[j] = add(b, I(.op = SGX535_FS_LOAD, .index = (uint16_t)j));
        }
        outputs(b, in[0], in[1], in[2], in[3]);
        const enum sgx535_fs_status a = sgx535_fs_compile(b->ir, b->n, &key, &unit);
        key.sampler[0].padded_cube = SGX535_FS_PADDED_POT_CHAIN;
        const enum sgx535_fs_status z = sgx535_fs_compile(b->ir, b->n, &key, &chain);
        compared++;
        CHECK(z == a);
        if (a == SGX535_FS_OK && z == SGX535_FS_OK) {
            compiled++;
            CHECK(chain.instruction_count == unit.instruction_count &&
                  !memcmp(chain.words, unit.words, unit.instruction_count * 8u));
        }
    }
    CHECK(compiled == 3u);
    printf("POT cube chain unit reads: %u cases, %u compiled word for word\n", compared, compiled);
    free(b);
}

/* Actual compiler/link pressure: a qualified form never refuses a
 * program that the direct form compiles and links. */
static void color_lod_pressure(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program old, changed;
    static struct sgx535_fs_variant v;
    const struct sgx535_fs_epilogue_key ep = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                              .colormask = 15,
                                              .stencil_pt = 1,
                                              .two_face = 1,
                                              .blend = 1,
                                              .rgb_src = SGX535_FS_CONSTANT_COLOR,
                                              .rgb_dst = SGX535_FS_ONE_MINUS_CONSTANT_COLOR,
                                              .alpha_src = SGX535_FS_ONE,
                                              .alpha_dst = SGX535_FS_ZERO};
    unsigned fallbacks = 0, checked = 0;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned n = 0; n <= 60; n++) {
        struct sgx535_fs_key key = key4();
        uint16_t tex;
        enum sgx535_fs_status a = read_over_live(b, &key, 2, n, &tex);
        old = body;
        key.sampler[3].fractional_lod_clamp = 1;
        enum sgx535_fs_status z = read_over_live(b, &key, 2, n, &tex);
        changed = body;
        if (a != SGX535_FS_OK || sgx535_fs_link(&old, &ep, &v) != SGX535_FS_OK)
            continue;
        checked++;
        CHECK(z == SGX535_FS_OK);
        if (z == SGX535_FS_OK)
            CHECK(sgx535_fs_link(&changed, &ep, &v) == SGX535_FS_OK);
        if (z == SGX535_FS_OK && changed.instruction_count == old.instruction_count &&
            !memcmp(changed.words, old.words, old.instruction_count * 8u))
            fallbacks++;
    }
    CHECK(checked && fallbacks);
    printf("fractional color LOD pressure: %u linked cases, %u direct-form fallbacks\n", checked,
           fallbacks);
    free(b);
}

/* A nested read keeps the direct form's sampler program. */
static void color_lod_unaffected(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program a, z;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned biased = 0; biased < 2; biased++) {
        struct sgx535_fs_key key = {0};
        key.varying[0].components = 2;
        b->n = 0;
        uint16_t u = add(b, I(.op = SGX535_FS_INPUT)),
                 v = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                 q = add(b, I(.op = SGX535_FS_UNIFORM));
        add(b, I(.op = SGX535_FS_IF, .src = {q}));
        uint16_t t = add(b, I(.op = SGX535_FS_TEX, .dim = 2,
                              .comp = biased ? SGX535_FS_TEX_BIAS : SGX535_FS_TEX_IMPLICIT,
                              .src = {u, v, q}));
        add(b, I(.op = SGX535_FS_ENDIF));
        uint16_t c = add(b, I(.op = SGX535_FS_TEXC, .src = {t}));
        outputs(b, c, c, c, c);
        const enum sgx535_fs_status before = sgx535_fs_compile(b->ir, b->n, &key, &a);
        key.sampler[0].fractional_lod_clamp = 1;
        const enum sgx535_fs_status after = sgx535_fs_compile(b->ir, b->n, &key, &z);
        CHECK(before == SGX535_FS_OK && after == before);
        if (before == SGX535_FS_OK && after == before) {
            CHECK(a.instruction_count == z.instruction_count &&
                  a.constant_count == z.constant_count && a.iteration_count == z.iteration_count &&
                  !memcmp(a.words, z.words, a.instruction_count * 8u) &&
                  !memcmp(a.constant, z.constant, a.constant_count * sizeof(a.constant[0])) &&
                  !memcmp(a.iteration, z.iteration, a.iteration_count * sizeof(a.iteration[0])));
        }
    }
    free(b);
}

static void color_fractional_lod(void)
{
    static const struct {
        uint8_t mode;
        float step, lod, min, max, want; /* LOD: the read's own, or its bias */
        float bias;                      /* the sampler's */
    } cases[] = {
        {SGX535_FS_TEX_IMPLICIT, 1.0f / 32, 0, .5f, 1000, .5f, 0},
        {SGX535_FS_TEX_IMPLICIT, 1, 0, -1000, .5f, .5f, 0},
        {SGX535_FS_TEX_IMPLICIT, 1.0f / 16, 0, .25f, 1.75f, 1, 0},
        {SGX535_FS_TEX_IMPLICIT, 0, 0, .5f, 2, .5f, 0},
        {SGX535_FS_TEX_LOD, 0, 1.75f, 1.25f, 1.5f, 1.5f, 0},
        {SGX535_FS_TEX_LOD, 0, -3, .5f, 4, .5f, 0},
        {SGX535_FS_TEX_LOD, 0, 2.25f, -1000, 1000, 2.25f, 0},
        {SGX535_FS_TEX_IMPLICIT, 1.0f / 16, 0, .5f, 1000, .5f, 0},
        /* GL adds both biases, limits their sum, then clamps */
        {SGX535_FS_TEX_BIAS, 1.0f / 32, 1.25f, .5f, 1000, 1.25f, 0},
        {SGX535_FS_TEX_BIAS, 1.0f / 32, 1.25f, -1000, .75f, .75f, 0},
        {SGX535_FS_TEX_IMPLICIT, 1.0f / 16, 0, .5f, 1000, 1.75f, .75f},
        {SGX535_FS_TEX_IMPLICIT, 1.0f / 16, 0, .5f, 1000, .5f, -.75f},
        {SGX535_FS_TEX_BIAS, 1.0f / 4, -7, .5f, 1000, 1, 5},
        {SGX535_FS_TEX_BIAS, 1.0f / 32, 5, .5f, 1000, 3.875f, 1},
        {SGX535_FS_TEX_LOD, 0, 1.5f, .5f, 1000, 2, .5f},
    };
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program p;
    static struct sgx535_sim sim;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned n = 0; n < sizeof(cases) / sizeof(cases[0]); n++) {
        struct sgx535_fs_key key = {0};
        key.varying[0].components = 2;
        key.sampler[0].fractional_lod_clamp = cases[n].bias != 0 ? 2 : 1;
        b->n = 0;
        const uint16_t u = add(b, I(.op = SGX535_FS_INPUT)),
                       v = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                       l = add(b, I(.op = SGX535_FS_UNIFORM)),
                       tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .comp = cases[n].mode,
                                      .src = {u, v, l})),
                       c = add(b, I(.op = SGX535_FS_TEXC, .src = {tex}));
        outputs(b, c, c, c, c);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK);
        CHECK(p.iteration_count == 1 && !p.iteration[0].texture);
        memcpy(code, p.words, p.instruction_count * 8u);
        code[p.instruction_count * 2u] = 0;
        code[p.instruction_count * 2u + 1u] = 0xf8040140u;
        memset(&sim, 0, sizeof(sim));
        struct color_clamp_oracle oracle = {&sim, cases[n].want, 0};
        sim.sample = color_clamp_sample;
        sim.sample_data = &oracle;
        for (unsigned k = 1; k < p.constant_count; k++) {
            const struct sgx535_fs_constant *z = &p.constant[k];
            if (z->kind == SGX535_FS_CONSTANT_LITERAL)
                sim.sa[k] = z->value;
            else if (z->kind == SGX535_FS_CONSTANT_TEXSIZE)
                sim.sa[k] = sgx535_sim_bits(n == 7 ? 16.0f : 32.0f);
            else if (z->kind == SGX535_FS_CONSTANT_UNIFORM)
                sim.sa[k] = sgx535_sim_bits(cases[n].lod);
            else if (z->kind == SGX535_FS_CONSTANT_LOD)
                sim.sa[k] = sgx535_sim_bits((const float[]){cases[n].bias, cases[n].min,
                                                            cases[n].max, 3.875f}[z->value & 3u]);
            else if (z->kind == SGX535_FS_CONSTANT_TEXTURE_LOD)
                sim.sa[k] = 0x7e000000u;
            else
                CHECK(false);
        }
        for (unsigned pixel = 0; pixel < 4; pixel++) {
            sim.pixel[pixel].pa[p.iteration[0].pa] =
                sgx535_sim_bits((float)(pixel & 1u) * cases[n].step);
            sim.pixel[pixel].pa[p.iteration[0].pa + 1u] =
                sgx535_sim_bits((float)(pixel >> 1) * cases[n].step);
        }
        const bool ran = sgx535_sim_run(&sim, code, p.instruction_count + 1u);
        if (!ran)
            fprintf(stderr, "color clamp case %u: %s\n", n, sim.error);
        CHECK(ran);
        CHECK(oracle.calls == 4);
    }
    free(b);
}

/* A read at an explicit LOD names its own state words (SGX535_FS_TEXTURE_EXPLICIT), one of the
 * quad's own level or with a bias the unit's: a program that reads a unit in all three ways has
 * both triples, each read its own. */
static void explicit_state_words(void)
{
    static const uint8_t modes[] = {SGX535_FS_TEX_IMPLICIT, SGX535_FS_TEX_BIAS, SGX535_FS_TEX_LOD};
    static struct sgx535_fs_program p;
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned set = 1; set < 8; set++) {
        struct sgx535_fs_key key = {.varying = {{SGX535_FS_SMOOTH, 2, 0}}};
        uint16_t sum = 0;
        unsigned words[2] = {0}, reads[2] = {0};
        bool first = true;
        key.sampler[0].result = SGX535_FS_RESULT_U8X4;
        b->n = 0;
        const uint16_t u = add(b, I(.op = SGX535_FS_INPUT)),
                       v = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                       w = op2(b, SGX535_FS_MUL, u, v); /* no read is the PDS's */
        for (unsigned m = 0; m < 3; m++) {
            if (!(set >> m & 1u))
                continue;
            const uint16_t tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .comp = modes[m],
                                          .src = {w, v, modes[m] ? u : (uint16_t)0})),
                           c = add(b, I(.op = SGX535_FS_TEXC, .src = {tex}));
            sum = first ? c : op2(b, SGX535_FS_ADD, sum, c);
            first = false;
        }
        outputs(b, sum, sum, sum, sum);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK);
        for (uint32_t c = 1; c < p.constant_count; c++)
            if (p.constant[c].kind == SGX535_FS_CONSTANT_TEXTURE)
                words[(p.constant[c].value & SGX535_FS_TEXTURE_EXPLICIT) != 0]++;
        CHECK(words[0] == (set & 3u ? 3u : 0u) && words[1] == (set & 4u ? 3u : 0u));
        for (uint32_t k = 0; k < p.instruction_count; k++) {
            char text[128];
            unsigned sa = 0;
            CHECK(sgx535_sim_text(p.words[2u * k], p.words[2u * k + 1u], text, sizeof(text)));
            if (!strstr(text, "smp2d"))
                continue;
            const char *at = strstr(text, "sa");
            const bool replace = strstr(text, "replace") != NULL;
            CHECK(at && sscanf(at, "sa%u", &sa) == 1 && sa < p.constant_count);
            CHECK(p.constant[sa].kind == SGX535_FS_CONSTANT_TEXTURE &&
                  p.constant[sa].value == (replace ? SGX535_FS_TEXTURE_EXPLICIT : 0u));
            reads[replace]++;
        }
        CHECK(reads[0] == (set & 1u) + (set >> 1 & 1u) && reads[1] == set >> 2);
    }
    free(b);
}

/* A shadow read of a depth chain (GL 2.1 3.8.14, table 3.27): NEAREST in a level, no mip
 * blend, each pixel's 1.0 where the clamped reference OP its one texel's depth (filtered
 * ones: depth_contract_cases). */
static void depth_chain_shadow(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program p;
    static struct sgx535_sim sim;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    static const float lambdas[] = {-1, 0, .25f, .75f, 1, 2.5f, 20};
    static const float references[] = {-.5f, .01f, .1f, .25f, .5f};
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned func = 0; func < 8; func++)
        for (unsigned mip = 0; mip < 2; mip++)
            for (unsigned mode = 0; mode < 3; mode++)
                for (unsigned rf = 0; rf < sizeof(references) / sizeof(references[0]); rf++) {
                    struct sgx535_fs_key key = {0};
                    struct sgx535_fs_sampler *s = &key.sampler[0];
                    key.varying[0].components = 2;
                    s->result = SGX535_FS_RESULT_D24S8;
                    s->linear = 1;
                    s->depth_levels = 7;
                    s->depth_mip = (uint8_t)mip;
                    s->compare = (uint8_t)(func + 1u);
                    b->n = 0;
                    const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                                   y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                                   lod = add(b, I(.op = SGX535_FS_UNIFORM)),
                                   ref = add(b, I(.op = SGX535_FS_CONST,
                                                  .imm = sgx535_sim_bits(references[rf]))),
                                   tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .imm = 1,
                                                  .comp = mode == 1   ? SGX535_FS_TEX_LOD
                                                          : mode == 2 ? SGX535_FS_TEX_BIAS
                                                                      : SGX535_FS_TEX_IMPLICIT,
                                                  .src = {x, y, mode ? lod : ref, ref})),
                                   c = add(b, I(.op = SGX535_FS_TEXC, .src = {tex}));
                    outputs(b, c, c, c, c);
                    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK);
                    memcpy(code, p.words, p.instruction_count * 8u);
                    code[p.instruction_count * 2u] = 0;
                    code[p.instruction_count * 2u + 1u] = 0xf8040140u;
                    const unsigned state = depth_chain_state(&p, 4u, false);
                    for (unsigned t = 0; t < sizeof(lambdas) / sizeof(lambdas[0]); t++) {
                        const float rho = exp2f(lambdas[t]), controls[4] = {0, -1000, 1000, 3.875f};
                        memset(&sim, 0, sizeof(sim));
                        struct depth_chain_oracle oracle = {&sim, state, 64, 32};
                        sim.sample = depth_chain_sample;
                        sim.sample_data = &oracle;
                        depth_chain_constants(&sim, &p, 64, 32, 0, mode == 1 ? lambdas[t] : 0,
                                              controls);
                        for (unsigned pixel = 0; pixel < 4; pixel++) {
                            sim.pixel[pixel].pa[p.iteration[0].pa] =
                                sgx535_sim_bits(.3125f + (float)(pixel & 1u) * rho / 64);
                            sim.pixel[pixel].pa[p.iteration[0].pa + 1u] =
                                sgx535_sim_bits(.4375f + (float)(pixel >> 1) * rho / 32);
                        }
                        CHECK(sgx535_sim_run(&sim, code, p.instruction_count + 1u));
                        /* both axes step by rho texels: lambda is log2(rho) */
                        const float lambda = fminf(6, fmaxf(0, lambdas[t]));
                        const unsigned level =
                            mip && lambdas[t] > 0 ? (unsigned)fmaxf(0, ceilf(lambda - .5f)) : 0;
                        const float r = fminf(1, fmaxf(0, references[rf]));
                        for (unsigned pixel = 0; pixel < 4; pixel++) {
                            const float u = sgx535_sim_f32(sim.pixel[pixel].pa[p.iteration[0].pa]),
                                        v = sgx535_sim_f32(
                                            sim.pixel[pixel].pa[p.iteration[0].pa + 1u]),
                                        d = depth_chain_reference(level, 64, 32, u, v, false,
                                                                  &plain_depth);
                            const bool pass = func == 0   ? false
                                              : func == 1 ? r < d
                                              : func == 2 ? !(r < d) && !(r > d)
                                              : func == 3 ? r <= d
                                              : func == 4 ? r > d
                                              : func == 5 ? r < d || r > d
                                              : func == 6 ? r >= d
                                                          : true;
                            const float got = sgx535_sim_f32(sim.pixel[pixel].r[p.color[0].number]);
                            const float want = pass ? 1.0f : 0.0f;
                            if (fabsf(got - want) > 0)
                                fprintf(
                                    stderr,
                                    "depth chain shadow func=%u mip=%u mode=%u ref=%g lambda=%g "
                                    "pixel=%u got=%g depth=%g\n",
                                    func, mip, mode, (double)r, (double)lambdas[t], pixel,
                                    (double)got, (double)d);
                            CHECK(!(fabsf(got - want) > 0));
                        }
                    }
                }
    free(b);
}

static void depth_levels_in_use(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    static struct sgx535_fs_program p;
    static struct sgx535_sim sim;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    static const unsigned shapes[][3] = {{64, 32, 7}, {256, 128, 9}, {2048, 1024, 12}, {33, 17, 6},
                                         {1, 32, 6},  {8, 1, 1},     {33, 17, 1}};
    /* none halfway between two levels: there the last bit of the footprint decides */
    static const float lambdas[] = {-2, -.25f, 0, .25f, .5f, .75f, 1, 1.25f, 2.375f, 4, 20};
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned shape = 0; shape < sizeof(shapes) / sizeof(shapes[0]); shape++)
        for (unsigned filters = 0; filters < 4; filters++)
            for (unsigned mip = 0; mip < 3; mip++)
                for (unsigned mode = 0; mode < 3; mode++) {
                    struct sgx535_fs_key key = {0};
                    struct sgx535_fs_sampler *s = &key.sampler[0];
                    key.varying[0].components = 2;
                    s->result = SGX535_FS_RESULT_D24S8;
                    s->linear = 1;
                    s->depth_levels = (uint8_t)shapes[shape][2];
                    s->depth_min_linear = (uint8_t)(filters & 1u);
                    s->depth_mag_linear = (uint8_t)(filters >> 1);
                    s->depth_mip = (uint8_t)mip;
                    b->n = 0;
                    const uint16_t x = add(b, I(.op = SGX535_FS_INPUT)),
                                   y = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)),
                                   lod = add(b, I(.op = SGX535_FS_UNIFORM)),
                                   tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2,
                                                  .comp = mode == 1   ? SGX535_FS_TEX_LOD
                                                          : mode == 2 ? SGX535_FS_TEX_BIAS
                                                                      : SGX535_FS_TEX_IMPLICIT,
                                                  .src = {x, y, lod})),
                                   c = add(b, I(.op = SGX535_FS_TEXC, .src = {tex}));
                    outputs(b, c, c, c, c);
                    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_OK);
                    CHECK(p.instruction_count < 1024 && p.temps <= 64 && p.constant_count <= 128);
                    if (filters == 1 && mip == 2 && shape < 3 && !mode)
                        printf("depth chain %u levels: %u instructions, %u TEMP, %u SA\n",
                               s->depth_levels, p.instruction_count, p.temps, p.constant_count);
                    memcpy(code, p.words, p.instruction_count * 8u);
                    code[p.instruction_count * 2u] = 0;
                    code[p.instruction_count * 2u + 1u] = 0xf8040140u;
                    const unsigned state = depth_chain_state(
                        &p, mip == 2 && s->depth_levels > 1 ? 8u : 4u, s->depth_levels == 1);
                    for (unsigned clamps = 0; clamps < 3; clamps++)
                        for (unsigned t = 0; t < sizeof(lambdas) / sizeof(lambdas[0]); t++) {
                            const float bias = clamps == 2 ? .375f : 0,
                                        lo = clamps == 1 ? 1.25f : -1000,
                                        hi = clamps == 1 ? 2.75f : 1000;
                            const float rho = exp2f(lambdas[t]), w = (float)shapes[shape][0],
                                        h = (float)shapes[shape][1];
                            memset(&sim, 0, sizeof(sim));
                            struct depth_chain_oracle oracle = {&sim, state, shapes[shape][0],
                                                                shapes[shape][1]};
                            sim.sample = depth_chain_sample;
                            sim.sample_data = &oracle;
                            const float controls[4] = {bias, lo, hi, 3.875f};
                            depth_chain_constants(&sim, &p, shapes[shape][0], shapes[shape][1], 0,
                                                  mode == 1 ? lambdas[t] : .375f, controls);
                            for (unsigned pixel = 0; pixel < 4; pixel++) {
                                sim.pixel[pixel].pa[p.iteration[0].pa] =
                                    sgx535_sim_bits(.3125f + (float)(pixel & 1u) * rho / w);
                                sim.pixel[pixel].pa[p.iteration[0].pa + 1u] =
                                    sgx535_sim_bits(.4375f + (float)(pixel >> 1) * rho / h);
                            }
                            CHECK(sgx535_sim_run(&sim, code, p.instruction_count + 1u));
                            const float du = (sgx535_sim_f32(sim.pixel[1].pa[p.iteration[0].pa]) -
                                              sgx535_sim_f32(sim.pixel[0].pa[p.iteration[0].pa])) *
                                             w,
                                        dv = (sgx535_sim_f32(
                                                  sim.pixel[2].pa[p.iteration[0].pa + 1u]) -
                                              sgx535_sim_f32(
                                                  sim.pixel[0].pa[p.iteration[0].pa + 1u])) *
                                             h;
                            const float combined_bias =
                                fminf(3.875f, fmaxf(-3.875f, bias + (mode == 2 ? .375f : 0)));
                            float lambda =
                                (mode == 1 ? lambdas[t] : .5f * log2f(fmaxf(du * du, dv * dv))) +
                                combined_bias;
                            lambda = fminf(hi, fmaxf(lo, lambda));
                            const float crossover =
                                s->depth_mag_linear && !s->depth_min_linear && mip ? .5f : 0;
                            const bool magnified = lambda <= crossover,
                                       linear =
                                           magnified ? s->depth_mag_linear : s->depth_min_linear;
                            lambda = mip && !magnified
                                         ? fminf((float)(s->depth_levels - 1u), fmaxf(0, lambda))
                                         : 0;
                            const unsigned a = mip == 1 ? (unsigned)fmaxf(0, ceilf(lambda - .5f))
                                                        : (unsigned)floorf(lambda),
                                           z = a + 1u < s->depth_levels ? a + 1u : a;
                            const float f = mip == 2 ? lambda - floorf(lambda) : 0;
                            for (unsigned pixel = 0; pixel < 4; pixel++) {
                                const float u = sgx535_sim_f32(
                                                sim.pixel[pixel].pa[p.iteration[0].pa]),
                                            v = sgx535_sim_f32(
                                                sim.pixel[pixel].pa[p.iteration[0].pa + 1u]),
                                            left = depth_chain_reference(a, shapes[shape][0],
                                                                         shapes[shape][1], u, v,
                                                                         linear, &plain_depth),
                                            right = depth_chain_reference(z, shapes[shape][0],
                                                                          shapes[shape][1], u, v,
                                                                          linear, &plain_depth),
                                            got = sgx535_sim_f32(
                                                sim.pixel[pixel].r[p.color[0].number]);
                                if (fabsf(got - (left + (right - left) * f)) >= 0.00001f)
                                    fprintf(
                                        stderr,
                                        "depth mismatch shape=%u filters=%u mip=%u clamp=%u lambda=%g pixel=%u got=%g want=%g\n",
                                        shape, filters, mip, clamps, lambdas[t], pixel, (double)got,
                                        (double)(left + (right - left) * f));
                                CHECK(fabsf(got - (left + (right - left) * f)) < 0.00001f);
                            }
                        }
                    s->depth_levels = SGX535_FS_MAX_STRIDE_LEVELS + 1u;
                    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_ERR_UNSUPPORTED);
                }
    /* The real shared-SA and instruction budgets refuse complete programs,
     * rather than dropping high levels to make an admitted variant fit. */
    for (unsigned limit = 0; limit < 2; limit++) {
        struct sgx535_fs_key key = {0};
        key.varying[0].components = 2;
        b->n = 0;
        const uint16_t u = add(b, I(.op = SGX535_FS_INPUT)),
                       v = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
        uint16_t value = 0;
        for (unsigned k = 0; k < (limit ? 8u : 2u); k++) {
            const unsigned unit = limit ? 0 : k;
            key.sampler[unit].result = SGX535_FS_RESULT_D24S8;
            key.sampler[unit].linear = key.sampler[unit].depth_min_linear = 1;
            key.sampler[unit].depth_levels = 12;
            key.sampler[unit].depth_mip = 2;
            const uint16_t tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .index = (uint16_t)unit,
                                          .src = {u, v})),
                           lane = add(b, I(.op = SGX535_FS_TEXC, .src = {tex}));
            value = k ? op2(b, SGX535_FS_ADD, value, lane) : lane;
        }
        outputs(b, value, value, value, value);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &p) == SGX535_FS_ERR_LIMIT);
        CHECK(p.reason && strstr(p.reason, limit ? "code size" : "constants"));
    }
    free(b);
}

/* ---- a trilinear read of a volume in USE -------------------------------------------------- */
/* One quad on the model: COORD is the S, T and R of varying 2 for each pixel, WORD the
 * epilogue's word per pixel and COLOUR the four colour floats the body leaves before the
 * epilogue. The program was just compiled and linked by run(). */
static bool quad_run(const struct sgx535_fs_key *key, float coord[4][3], uint32_t word[4],
                     float colour[4][4])
{
    static struct sgx535_sim sim;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    struct inputs in;
    memset(&in, 0, sizeof(in));
    in.height = 64.0f;
    for (unsigned p = 0; p < 4; p++) {
        in.frag[p][3] = 1.0f;
        memcpy(in.varying[p][2], coord[p], 3 * sizeof(float));
    }
    load(&sim, key, &in);
    if (!sgx535_sim_run(&sim, variant.words, variant.instruction_count))
        return false;
    for (unsigned p = 0; p < 4; p++)
        word[p] = sim.pixel[p].o[0];
    /* the body alone, ended by the model's terminator word (as float_stride_levels does) */
    memcpy(code, body.words, 8u * body.instruction_count);
    code[2u * body.instruction_count] = 0;
    code[2u * body.instruction_count + 1u] = 0xf8040140u;
    load(&sim, key, &in);
    if (!sgx535_sim_run(&sim, code, body.instruction_count + 1u))
        return false;
    for (unsigned p = 0; p < 4; p++)
        for (unsigned c = 0; c < 4; c++) {
            CHECK(body.color_form == SGX535_FS_COLOR_WORD || body.color[c].bank == SGX535_USE_R);
            colour[p][c] = body_channel(&body, &sim.pixel[p], c);
        }
    return true;
}

/* GL 2.1 section 3.8.8's LINEAR filter on the S x S x DEPTH volume at COORD, in double: per axis
 * u (GL_CLAMP's clamped to [0, 1] first), i0 = floor(u N - 1/2), a = frac(u N - 1/2), the two
 * indices wrapped by the mode's table (REPEAT mod N, MIRRORED_REPEAT, the hardware axes'
 * CLAMP_TO_EDGE; for BORDER and CLAMP an index outside [0, N) is the border colour), and the
 * eight corners summed with the product of their weights. A texel is the image at its centre;
 * the colour of a corner is mixed whole, never as a weight. */
static void gl_volume_linear(unsigned sampler, const double coord[3], double out[4])
{
    const uint8_t *wrap = texture_key->sampler[sampler].wrap;
    long index[3][2];
    double alpha[3];
    for (unsigned k = 0; k < 3; k++) {
        const long n = (long)volume_extent(k);
        const double u = wrap[k] == SGX535_FS_WRAP_CLAMP ? fmin(fmax(coord[k], 0.0), 1.0)
                                                         : coord[k],
                     t = u * (double)n - 0.5;
        const long i0 = (long)floor(t);
        alpha[k] = t - (double)i0;
        for (unsigned m = 0; m < 2; m++) {
            long i = i0 + (long)m;
            if (wrap[k] == SGX535_FS_WRAP_REPEAT)
                i = (i % n + n) % n;
            else if (wrap[k] == SGX535_FS_WRAP_MIRRORED)
                i = (i % (2 * n) + 2 * n) % (2 * n), i = i < n ? i : 2 * n - 1 - i;
            else if (wrap[k] >= SGX535_FS_WRAP_BORDER)
                i = i < 0 || i >= n ? -1 : i;
            else
                i = i < 0 ? 0 : i >= n ? n - 1 : i;
            index[k][m] = i;
        }
    }
    out[0] = out[1] = out[2] = out[3] = 0.0;
    for (unsigned corner = 0; corner < 8; corner++) {
        double weight = 1.0;
        long at[3];
        float texel[4];
        for (unsigned k = 0; k < 3; k++) {
            weight *= corner >> k & 1u ? alpha[k] : 1.0 - alpha[k];
            at[k] = index[k][corner >> k & 1u];
        }
        const bool border = at[0] < 0 || at[1] < 0 || at[2] < 0;
        if (!border) {
            const float centre[3] = {((float)at[0] + 0.5f) / volume_extent(0),
                                     ((float)at[1] + 0.5f) / volume_extent(1),
                                     ((float)at[2] + 0.5f) / volume_extent(2)};
            stored(sampler, centre, 3, texel);
        }
        for (unsigned c = 0; c < 4; c++)
            out[c] += weight * (double)(border ? border_value(sampler, c) : texel[c]);
    }
}

/* Probe I of an axis: the edge values around its first and last texel centre, then (R only) the
 * slices' partial borders, else a random coordinate in [-0.4, 1.4]. */
static float volume_probe(unsigned axis, unsigned i, unsigned *seed)
{
    const float n = volume_extent(axis), edge[10] = {-0x1p-30f, 0.0f,
                                                     0.5f / n,  1.0f - 0.5f / n,
                                                     1.0f,      nextafterf(1.0f, 2.0f),
                                                     -0.03f,    0.03f,
                                                     0.97f,     1.03f};
    return i < (axis == 2 ? 10u : 6u) ? edge[i] : (float)(rnd(seed) % 1801 - 400) / 1000.0f;
}

/* One key of the volume sweep: S and T WRAP_ST, R WRAP_R, a RESULT texel, linear. */
static struct sgx535_fs_key volume_key(uint8_t result, unsigned s, unsigned t, unsigned r)
{
    struct sgx535_fs_key key = key4();
    key.sampler[3].result = result;
    key.sampler[3].linear = 1;
    key.sampler[3].wrap[0] = (uint8_t)s, key.sampler[3].wrap[1] = (uint8_t)t;
    key.sampler[3].wrap[2] = (uint8_t)r;
    return key;
}

/* NPOT nearest: an independent integer GL wrap oracle over poisoned padding. */
static void padded_volume_nearest(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    unsigned min_ins = ~0u, max_ins = 0, min_temps = ~0u, max_temps = 0, max_sa = 0;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned s = 0; s <= SGX535_FS_WRAP_BORDER; s++)
        for (unsigned t = 0; t <= SGX535_FS_WRAP_BORDER; t++)
            for (unsigned r = 0; r <= SGX535_FS_WRAP_BORDER; r++) {
                struct sgx535_fs_key key = volume_key(SGX535_FS_RESULT_U8X4, s, t, r);
                key.sampler[3].linear = 0;
                key.sampler[3].padded_volume = 1;
                volume_read(b);
                CHECK(run("padded-volume", b->ir, b->n, &key, 0, seed));
                CHECK(smp_count(&body, "smp3d") == 1);
                min_ins = body.instruction_count < min_ins ? body.instruction_count : min_ins;
                max_ins = body.instruction_count > max_ins ? body.instruction_count : max_ins;
                min_temps = body.temps < min_temps ? body.temps : min_temps;
                max_temps = body.temps > max_temps ? body.temps : max_temps;
                max_sa = body.constant_count > max_sa ? body.constant_count : max_sa;
                for (unsigned round = 0; round < 24; round++) {
                    float coord[4][3], colour[4][4];
                    uint32_t word[4];
                    for (unsigned p = 0; p < 4; p++)
                        for (unsigned k = 0; k < 3; k++)
                            coord[p][k] = round < 4
                                              ? (float[]){-0.01f, 0.0f, 1.0f, 1.01f}[round]
                                              : (float)((int)(rnd(seed) % 3201) - 1100) / 1000.0f;
                    padded_volume_fixture = true;
                    CHECK(quad_run(&key, coord, word, colour));
                    padded_volume_fixture = false;
                    for (unsigned p = 0; p < 4; p++) {
                        bool border = false;
                        float centre[3], expected[4];
                        for (unsigned k = 0; k < 3; k++) {
                            const int n = (int)padded_n[k];
                            int i = (int)floor((double)coord[p][k] * n);
                            const unsigned mode = key.sampler[3].wrap[k];
                            if (mode == SGX535_FS_WRAP_REPEAT)
                                i = (i % n + n) % n;
                            else if (mode == SGX535_FS_WRAP_MIRRORED) {
                                i = (i % (2 * n) + 2 * n) % (2 * n);
                                if (i >= n)
                                    i = 2 * n - 1 - i;
                            } else if (mode == SGX535_FS_WRAP_BORDER && (i < 0 || i >= n)) {
                                border = true;
                                i = 0;
                            } else if (i < 0)
                                i = 0;
                            else if (i >= n)
                                i = n - 1;
                            centre[k] = ((float)i + 0.5f) / (float)n;
                        }
                        padded_volume_oracle = true;
                        stored(3, centre, 3, expected);
                        padded_volume_oracle = false;
                        for (unsigned c = 0; c < 4; c++)
                            CHECK(fabsf(colour[p][c] -
                                        (border ? border_value(3, c) : expected[c])) < 0.0001f);
                    }
                }
            }
    if (!dump)
        printf("padded volume nearest: %u..%u instructions, %u..%u temps, at most %u SA\n", min_ins,
               max_ins, min_temps, max_temps, max_sa);
    struct sgx535_fs_key invalid = volume_key(SGX535_FS_RESULT_U8X4, 0, 0, 0);
    invalid.sampler[3].linear = 0;
    invalid.sampler[3].padded_volume = 1;
    const uint16_t tex = volume_read(b);
    b->ir[tex].comp = SGX535_FS_TEX_LOD;
    b->ir[tex].src[3] = b->ir[tex].src[0];
    CHECK(sgx535_fs_compile(b->ir, b->n, &invalid, &body) == SGX535_FS_ERR_UNSUPPORTED);
    texture_key = NULL;
    free(b);
}

/* The coordinates the unit samples, per pixel of the quad (unit_filter_chain). */
static float unit_seen[4][2];
static uint32_t unit_texel(void *data, unsigned sampler, unsigned plane, const float c[3],
                           unsigned dim)
{
    const struct sgx535_sim *sim = data;
    (void)sampler, (void)plane, (void)dim;
    unit_seen[sim->smp_pixel][0] = c[0], unit_seen[sim->smp_pixel][1] = c[1];
    return 0;
}

/* GL 2.1 3.8.8's LINEAR weights along one axis of N texels at U (in double from the F32 U):
 * i0 = floor(u N - 1/2) and i0 + 1 under REPEAT or MIRRORED_REPEAT, into W[N]. */
static void gl_axis_weights(float u, unsigned n, uint8_t mode, double *w)
{
    const double x = (double)u * n - 0.5, i0 = floor(x), a = x - i0;
    for (unsigned k = 0; k < 2; k++) {
        long long i = (long long)i0 + k, m = 2 * (long long)n;
        i = mode == SGX535_FS_WRAP_REPEAT ? ((i % n) + n) % n : ((i % m) + m) % m;
        if (mode == SGX535_FS_WRAP_MIRRORED && i >= (long long)n)
            i = m - 1 - i;
        w[i] += k ? a : 1.0 - a;
    }
}

/* The texture unit's LINEAR weights along one axis at the sampled C, in double: on a copy of
 * N + 2 texels whose first and last are the edges' wrapped neighbours (APRON), else on the N
 * texels themselves; CLAMP_TO_EDGE either way. Folded back onto the N texels, into W[N]. The
 * map's 1/128-texel bias, which the unit's sub-texel truncation absorbs on the device, is
 * taken off first: this model filters exactly. */
static void unit_axis_weights(float c, unsigned n, bool apron, double *w)
{
    const unsigned p = apron ? n + 2u : n;
    const double x = (double)c * p - 0.5 - 1.0 / 128.0, i0 = floor(x), a = x - i0;
    for (unsigned k = 0; k < 2; k++) {
        long long i = (long long)i0 + k;
        i = i < 0 ? 0 : i >= (long long)p ? (long long)p - 1 : i;
        if (apron)
            i = (i - 1 + (long long)n) % (long long)n;
        w[i] += k ? a : 1.0 - a;
    }
}

/* A one-level stride read whose wrap is the USE's and whose filter the
 * texture unit's. Each axis' chain runs on the USE model; the unit's weights at the sampled
 * coordinates must be GL's at the original ones within 2^-11 per texel: exact centres, both
 * seams and a hair past them, the fold, 1 and 2 texels, odd sizes, negative and huge
 * coordinates. Also prints how far the worst exact centre lands from a texel centre. */
static void unit_filter_chain(void)
{
    static const unsigned sizes[] = {1, 2, 3, 33, 100, 296, 2046};
    static const float shifts[] = {0.0f, -1.0f, -3.0f, 5.0f, 1000.0f, -1000.0f};
    static double gl[2048], hw[2048];
    struct builder *b = calloc(1, sizeof(*b));
    double worst = 0.0, centre[2] = {0.0, 0.0};
    unsigned cases = 0;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned mirrored = 0; mirrored < 2; mirrored++) {
        const uint8_t mode = mirrored ? SGX535_FS_WRAP_MIRRORED : SGX535_FS_WRAP_REPEAT;
        struct sgx535_fs_key key = key4();
        key.sampler[3].result = SGX535_FS_RESULT_U8X4;
        key.sampler[3].wrap[0] = key.sampler[3].wrap[1] = mode;
        key.sampler[3].apron = mirrored ? 2u : 1u;
        b->n = 0;
        const uint16_t u = add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = 0)),
                       v = add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = 1)),
                       tex = add(b, I(.op = SGX535_FS_TEX, .index = 3, .dim = 2, .src = {u, v}));
        texel_outputs(b, tex);
        CHECK(run(mirrored ? "unit-filter-mirrored" : "unit-filter-apron", b->ir, b->n, &key, 0,
                  NULL));
        CHECK(smp_count(&body, "smp2d") == 1);
        for (unsigned sw = 0; sw < sizeof(sizes) / sizeof(sizes[0]); sw++) {
            const unsigned w = sizes[sw], h = sizes[sizeof(sizes) / sizeof(sizes[0]) - 1u - sw];
            apron_n[0] = w, apron_n[1] = h;
            /* per axis: centres of the first, second, middle and last texel, the seams, a
             * float's step past them, a quarter and three quarters of a texel */
            float at[12];
            const float n = (float)w;
            at[0] = 0.5f / n, at[1] = 1.5f / n, at[2] = ((float)(w / 2u) + 0.5f) / n;
            at[3] = (n - 0.5f) / n, at[4] = 0.0f, at[5] = 1.0f, at[6] = -0x1p-24f;
            at[7] = 0x1.000002p0f, at[8] = 0x1.fffffep-1f, at[9] = 0x1p-24f;
            at[10] = 0.25f / n, at[11] = (n - 0.25f) / n;
            for (unsigned sh = 0; sh < sizeof(shifts) / sizeof(shifts[0]); sh++)
                for (unsigned q = 0; q < 12; q += 4) {
                    static struct sgx535_sim sim;
                    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
                    struct inputs in;
                    float coord[4][2];
                    memset(&in, 0, sizeof(in));
                    in.height = 64.0f;
                    for (unsigned p = 0; p < 4; p++) {
                        coord[p][0] = at[q + p] + shifts[sh];
                        coord[p][1] = at[(q + p + 5u) % 12u] + shifts[sh];
                        in.frag[p][3] = 1.0f;
                        in.varying[p][2][0] = coord[p][0], in.varying[p][2][1] = coord[p][1];
                    }
                    memcpy(code, body.words, 8u * body.instruction_count);
                    code[2u * body.instruction_count] = 0;
                    code[2u * body.instruction_count + 1u] = 0xf8040140u;
                    load(&sim, &key, &in);
                    sim.sample = unit_texel, sim.sample_data = &sim;
                    CHECK(sgx535_sim_run(&sim, code, body.instruction_count + 1u));
                    for (unsigned p = 0; p < 4; p++)
                        for (unsigned k = 0; k < 2; k++) {
                            const unsigned size = k ? h : w;
                            memset(gl, 0, size * sizeof(double));
                            memset(hw, 0, size * sizeof(double));
                            gl_axis_weights(coord[p][k], size, mode, gl);
                            unit_axis_weights(unit_seen[p][k], size, !mirrored, hw);
                            double error = 0.0;
                            for (unsigned i = 0; i < size; i++)
                                error += fabs(gl[i] - hw[i]);
                            CHECK(error <= 0x1p-11);
                            if (error > 0x1p-11)
                                fprintf(stderr, "unit filter %s %u at %.9g: error %.3g\n",
                                        mirrored ? "mirrored" : "apron", size, (double)coord[p][k],
                                        error);
                            worst = fmax(worst, error);
                            /* the unshifted exact centres (the first set's first coordinates) */
                            if (!sh && q == 0 && k == 0) {
                                const double x =
                                    (double)unit_seen[p][k] * (mirrored ? size : size + 2u) - 0.5 -
                                    1.0 / 128.0;
                                centre[mirrored] = fmax(centre[mirrored], fabs(x - nearbyint(x)));
                            }
                            cases++;
                        }
                }
        }
    }
    printf("unit filter chain: %u axis reads, worst weight error %.3g, worst exact centre off by "
           "%.3g (apron) and %.3g (fold) texel\n",
           cases, worst, centre[0], centre[1]);
    free(b);
}

/* A clamped unit's bias (apron BIAS, both wraps the hardware's): every read of such a unit is
 * USE's, with no .skipinv, and reaches the unit sgx535_fs_npot_bias_steps(n) / 1024 texel higher
 * on an NPOT axis of n texels and unchanged on a POT one (docs/internals/mesa/resources.md#linear-coordinate-bias).
 * Forms: an unchanged smooth varying's s and t (once the PDS's read), its t and s (computed), its
 * p and q (a packed pair), and a flat varying's s and t (iterated, never the PDS's read). */
static void unit_clamp_bias(void)
{
    static const unsigned sizes[][2] = {{1280, 800}, {1024, 16}, {1280, 16}, {64, 64}, {900, 37}};
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    if (!b)
        return;
    /* the measured windows: 37-800 exact at 14, 900 at 15, 1000 at 16; 15 above 1024 */
    CHECK(sgx535_fs_npot_bias_steps(37) == 14u && sgx535_fs_npot_bias_steps(831) == 14u &&
          sgx535_fs_npot_bias_steps(832) == 14u && sgx535_fs_npot_bias_steps(900) == 15u &&
          sgx535_fs_npot_bias_steps(1000) == 16u && sgx535_fs_npot_bias_steps(1280) == 15u &&
          sgx535_fs_npot_bias_steps(2047) == 15u);
    struct sgx535_fs_key key = key4();
    key.sampler[3].result = SGX535_FS_RESULT_U8X4;
    key.sampler[3].apron = SGX535_FS_APRON_BIAS;
    static const char *const names[] = {"unit-clamp-bias-iterated", "unit-clamp-bias-computed",
                                        "unit-clamp-bias-packed", "unit-clamp-bias-flat"};
    static const uint8_t comps[][2] = {{0, 1}, {1, 0}, {2, 3}, {0, 1}};
    for (unsigned form = 0; form < 4; form++) {
        b->n = 0;
        key.varying[2].interp = form == 3 ? SGX535_FS_FLAT : SGX535_FS_SMOOTH;
        const unsigned cs = comps[form][0], ct = comps[form][1];
        const uint16_t u = add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = (uint8_t)cs)),
                       v = add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = (uint8_t)ct)),
                       tex = add(b, I(.op = SGX535_FS_TEX, .index = 3, .dim = 2, .src = {u, v}));
        texel_outputs(b, tex);
        CHECK(run(names[form], b->ir, b->n, &key, 0, NULL));
        /* no PDS read: USE samples it after the map, at the quad's LOD (no .skipinv) */
        CHECK(smp_count(&body, "smp2d") == 1 && body.uses_derivatives);
        for (unsigned z = 0; z < sizeof(sizes) / sizeof(sizes[0]); z++) {
            static struct sgx535_sim sim;
            static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
            struct inputs in;
            apron_n[0] = sizes[z][0], apron_n[1] = sizes[z][1];
            memset(&in, 0, sizeof(in));
            in.height = 64.0f;
            for (unsigned p = 0; p < 4; p++) {
                /* texel centres across the image, s in comp CS and t in CT */
                in.varying[p][2][cs] =
                    ((float)(p * (sizes[z][0] / 4u) + 3u) + 0.5f) / (float)sizes[z][0];
                in.varying[p][2][ct] =
                    ((float)(p * (sizes[z][1] / 4u) + 1u) + 0.5f) / (float)sizes[z][1];
                in.frag[p][3] = 1.0f;
            }
            memcpy(code, body.words, 8u * body.instruction_count);
            code[2u * body.instruction_count] = 0;
            code[2u * body.instruction_count + 1u] = 0xf8040140u;
            load(&sim, &key, &in);
            sim.sample = unit_texel, sim.sample_data = &sim;
            CHECK(sgx535_sim_run(&sim, code, body.instruction_count + 1u));
            for (unsigned p = 0; p < 4; p++)
                for (unsigned k = 0; k < 2; k++) {
                    const unsigned n = sizes[z][k];
                    const double given = in.varying[p][2][k ? ct : cs],
                                 bias = n & (n - 1u) ? sgx535_fs_npot_bias_steps(n) / 1024.0 : 0.0,
                                 off = (double)unit_seen[p][k] * n - given * n - bias;
                    CHECK(fabs(off) <= 0x1p-12 * n);
                    if (!(n & (n - 1u)))
                        CHECK(unit_seen[p][k] == (float)given);
                }
        }
    }
    key.varying[2].interp = SGX535_FS_SMOOTH;
    free(b);
}

/* Rectangular padded volumes: logical eight-corner GL reference against the USE model. */
static void padded_volume_linear(unsigned *seed)
{
    static const unsigned sizes[][6] = {
        {9, 7, 3, 16, 8, 4}, {7, 3, 1, 8, 4, 1}, {3, 9, 7, 4, 16, 8}};
    static const uint8_t results[] = {SGX535_FS_RESULT_U8X4, SGX535_FS_RESULT_U8,
                                      SGX535_FS_RESULT_U88};
    struct builder *b = calloc(1, sizeof(*b));
    unsigned min_i = ~0u, max_i = 0, min_t = ~0u, max_t = 0, max_sa = 0, values = 0;
    CHECK(b != NULL);
    if (!b)
        return;
    volume_fixture.active = true;
    padded_linear = true;
    for (unsigned shape = 0; shape < sizeof(sizes) / sizeof(sizes[0]); shape++) {
        memcpy(padded_n, sizes[shape], sizeof(padded_n));
        memcpy(padded_p, sizes[shape] + 3, sizeof(padded_p));
        for (unsigned fmt = 0; fmt < sizeof(results); fmt++)
            for (unsigned s = 0; s <= SGX535_FS_WRAP_CLAMP; s++)
                for (unsigned t = 0; t <= SGX535_FS_WRAP_CLAMP; t++)
                    for (unsigned r = 0; r <= SGX535_FS_WRAP_CLAMP; r++) {
                        struct sgx535_fs_key key = volume_key(results[fmt], s, t, r);
                        key.sampler[3].padded_volume = 1;
                        volume_read(b);
                        CHECK(run("padded-volume-linear", b->ir, b->n, &key, 0, seed));
                        CHECK(smp_count(&body, "smp3d") == 8 && smp_reads(&body) == 0 &&
                              smp_count(&body, "smp3dreplace") == 0);
                        min_i = body.instruction_count < min_i ? body.instruction_count : min_i;
                        max_i = body.instruction_count > max_i ? body.instruction_count : max_i;
                        min_t = body.temps < min_t ? body.temps : min_t;
                        max_t = body.temps > max_t ? body.temps : max_t;
                        max_sa = body.constant_count > max_sa ? body.constant_count : max_sa;
                        float unique[32][3];
                        unsigned count = 0;
                        /* Generate all original tuples in original order, including the random
                         * draws on repeated indices. Only identical triples can share a lane. */
                        for (unsigned round = 0; round < 8; round++)
                            for (unsigned p = 0; p < 4; p++) {
                                float tuple[3];
                                for (unsigned k = 0; k < 3; k++)
                                    tuple[k] = volume_probe(k, round + p, seed);
                                unsigned j = 0;
                                while (j < count && memcmp(unique[j], tuple, sizeof(tuple)))
                                    j++;
                                if (j == count)
                                    memcpy(unique[count++], tuple, sizeof(tuple));
                            }
                        for (unsigned first = 0; first < count; first += 4) {
                            float coord[4][3], colour[4][4];
                            uint32_t word[4];
                            const unsigned lanes = count - first < 4 ? count - first : 4;
                            for (unsigned p = 0; p < 4; p++)
                                memcpy(coord[p], unique[first + (p < lanes ? p : 0)],
                                       sizeof(coord[p]));
                            padded_volume_fixture = true;
                            CHECK(quad_run(&key, coord, word, colour));
                            padded_volume_fixture = false;
                            for (unsigned p = 0; p < lanes; p++) {
                                const double c[3] = {coord[p][0], coord[p][1], coord[p][2]};
                                double expected[4];
                                gl_volume_linear(3, c, expected);
                                for (unsigned k = 0; k < 4; k++) {
                                    CHECK(fabs((double)colour[p][k] - expected[k]) <= 0x1p-12);
                                    values++;
                                }
                            }
                        }
                    }
    }
    if (!dump)
        printf("padded linear: %u values, %u..%u instructions, %u..%u temps, <=%u SA\n", values,
               min_i, max_i, min_t, max_t, max_sa);
    struct sgx535_fs_key invalid = volume_key(SGX535_FS_RESULT_U8X4, 0, 0, 0);
    invalid.sampler[3].padded_volume = 1;
    uint16_t tex = volume_read(b);
    b->ir[tex].comp = SGX535_FS_TEX_LOD;
    b->ir[tex].src[3] = b->ir[tex].src[0];
    CHECK(sgx535_fs_compile(b->ir, b->n, &invalid, &body) == SGX535_FS_ERR_UNSUPPORTED);
    unsigned room[2];
    for (unsigned border = 0; border < 2; border++) {
        struct sgx535_fs_key key =
            volume_key(SGX535_FS_RESULT_U8X4, SGX535_FS_WRAP_REPEAT, SGX535_FS_WRAP_REPEAT,
                       border ? SGX535_FS_WRAP_BORDER : SGX535_FS_WRAP_REPEAT);
        key.sampler[3].padded_volume = 1;
        unsigned live = 0;
        while (live < 64 && read_over_live(b, &key, 3, live, &tex) == SGX535_FS_OK)
            live++;
        CHECK(live < 64 && read_over_live(b, &key, 3, live, &tex) == SGX535_FS_ERR_LIMIT &&
              body.reason && !strcmp(body.reason, "temporaries") && body.failed_at == tex);
        room[border] = live;
    }
    if (!dump)
        printf("padded linear live values: %u unbordered, %u bordered\n", room[0], room[1]);
    padded_linear = volume_fixture.active = false;
    const unsigned n[3] = {9, 7, 3}, p[3] = {16, 8, 4};
    memcpy(padded_n, n, sizeof(n));
    memcpy(padded_p, p, sizeof(p));
    texture_key = NULL;
    free(b);
}

/* GL 2.1 section 3.8.8's NEAREST filter on the volume_extent volume at COORD: per axis
 * i = floor(u N), wrapped by the mode's table as gl_volume_linear's; *NEAR the smallest distance
 * of a u N to an integer. */
static void gl_volume_nearest(unsigned sampler, const double coord[3], double out[4], double *near)
{
    const uint8_t *wrap = texture_key->sampler[sampler].wrap;
    float centre[3], texel[4];
    bool border = false;
    *near = 1.0;
    for (unsigned k = 0; k < 3; k++) {
        const long n = (long)volume_extent(k);
        const double t = coord[k] * (double)n;
        long i = (long)floor(t);
        *near = fmin(*near, fmin(t - floor(t), ceil(t) - t));
        if (wrap[k] == SGX535_FS_WRAP_REPEAT)
            i = (i % n + n) % n;
        else if (wrap[k] == SGX535_FS_WRAP_MIRRORED)
            i = (i % (2 * n) + 2 * n) % (2 * n), i = i < n ? i : 2 * n - 1 - i;
        else if (wrap[k] == SGX535_FS_WRAP_BORDER && (i < 0 || i >= n))
            border = true, i = 0;
        else
            i = i < 0 ? 0 : i >= n ? n - 1 : i;
        centre[k] = ((float)i + 0.5f) / volume_extent(k);
    }
    if (!border)
        stored(sampler, centre, 3, texel);
    for (unsigned c = 0; c < 4; c++)
        out[c] = border ? border_value(sampler, c) : texel[c];
}

/* Whether BODY, a mixed padded volume read of varying 2 at pa0 under the volume fixture's key,
 * opens with GL's choice derived by hand: the coordinates copied to r1..r3; rho squared in x
 * into r4 and in y into r5 as the sum over S, T and R of (gradient times the logical size, the
 * TEXSIZE constants)^2, r6 the scratch; the larger into r4; the nearest flag r0 set for the
 * minification filter, then, where r4 - 1 <= 0 (magnified), for the magnification one. */
static bool mixed_choice(const struct sgx535_fs_program *p, bool min_linear)
{
    const struct sgx535_use_operand none = {SGX535_USE_R, 0, 0},
                                    zero = {SGX535_USE_C, SGX535_USE_C_ZERO, 0},
                                    one = {SGX535_USE_C, SGX535_USE_C_ONE, 0};
    struct sgx535_use_operand r[7], size[3];
    struct sgx535_use_instruction want[25];
    unsigned w = 0;
    for (unsigned k = 0; k < 7; k++)
        r[k] = (struct sgx535_use_operand){SGX535_USE_R, (uint8_t)k, 0};
    for (unsigned k = 0; k < 3; k++) {
        size[k] = none;
        for (uint32_t c = 1; c < p->constant_count; c++)
            if (p->constant[c].kind == SGX535_FS_CONSTANT_TEXSIZE &&
                p->constant[c].value == (3u << 2 | k))
                size[k] = (struct sgx535_use_operand){SGX535_USE_SA, (uint8_t)c, 0};
        if (size[k].bank != SGX535_USE_SA)
            return false;
        want[w++] =
            (struct sgx535_use_instruction){.opcode = SGX535_USE_MOV,
                                            .dst = r[1 + k],
                                            .src = {none, {SGX535_USE_PA, (uint8_t)k, 0}, none}};
    }
    for (unsigned axis = 0; axis < 2; axis++)
        for (unsigned k = 0; k < 3; k++) {
            want[w++] =
                (struct sgx535_use_instruction){.opcode = axis ? SGX535_USE_FDSY : SGX535_USE_FDSX,
                                                .dst = r[6],
                                                .src = {none, r[1 + k], r[1 + k]}};
            want[w++] = (struct sgx535_use_instruction){
                .opcode = SGX535_USE_FMAD, .dst = r[6], .src = {r[6], size[k], zero}};
            want[w++] =
                (struct sgx535_use_instruction){.opcode = SGX535_USE_FMAD,
                                                .dst = r[4 + axis],
                                                .src = {r[6], r[6], k ? r[4 + axis] : zero}};
        }
    want[w++] = (struct sgx535_use_instruction){
        .opcode = SGX535_USE_FMAX, .dst = r[4], .src = {none, r[4], r[5]}};
    want[w++] = (struct sgx535_use_instruction){
        .opcode = SGX535_USE_MOV, .dst = r[0], .src = {none, min_linear ? zero : one, none}};
    want[w++] = (struct sgx535_use_instruction){.opcode = SGX535_USE_TEST,
                                                .alu = SGX535_USE_ALU_FSUB,
                                                .test = SGX535_USE_TEST_LE,
                                                .src = {none, r[4], one}};
    want[w++] = (struct sgx535_use_instruction){.opcode = SGX535_USE_MOV,
                                                .pred = 1,
                                                .dst = r[0],
                                                .src = {none, min_linear ? one : zero, none}};
    for (unsigned k = 0; k < w; k++) {
        uint32_t words[2];
        if (k >= p->instruction_count || sgx535_use_encode(&want[k], words) != SGX535_USE_OK ||
            p->words[2u * k] != words[0] || p->words[2u * k + 1u] != words[1])
            return false;
    }
    return true;
}

/* Mixed filters on a padded 9x7x3 volume (16x8x4 stored), no mip filter: GL's c is 0, so a
 * pixel magnifies where lambda <= 0 (rho squared <= 1, rho from the quad's coarse gradients of
 * all three logical axes) and minifies elsewhere; each pixel against that filter's GL reference
 * over every S, T and R wrap the form takes (GL_CLAMP is refused before the key). Quads magnify,
 * or minify along S, along R only (a 2D rho would magnify) or along y only. The choice's
 * USE is the hand-derived sequence below; the read after it is the linear form's with the
 * nearest flag. */
static void padded_volume_mixed(unsigned *seed)
{
    /* the quad's x and y steps in logical texels per axis; rho squared 1/16, 1/2, 4, 9/4, 9/4 */
    static const float steps[][2][3] = {{{0.25f, 0, 0}, {0, 0.25f, 0}},
                                        {{0.5f, 0.5f, 0}, {0, 0, 0.5f}},
                                        {{2.0f, 0, 0}, {0, 0.25f, 0}},
                                        {{0, 0, 1.5f}, {0, 0, 0}},
                                        {{0.25f, 0, 0}, {0, 1.5f, 0}}};
    static const unsigned n[3] = {9, 7, 3}, p[3] = {16, 8, 4};
    struct builder *b = calloc(1, sizeof(*b));
    unsigned values[2][2] = {{0, 0}, {0, 0}}, skipped = 0, min_i = ~0u, max_i = 0, max_t = 0;
    CHECK(b != NULL);
    if (!b)
        return;
    volume_fixture.active = true;
    padded_linear = true;
    memcpy(padded_n, n, sizeof(n));
    memcpy(padded_p, p, sizeof(p));
    for (unsigned form = SGX535_FS_VOLUME_MIN_LINEAR; form <= SGX535_FS_VOLUME_MAG_LINEAR; form++)
        for (unsigned s = 0; s <= SGX535_FS_WRAP_BORDER; s++)
            for (unsigned t = 0; t <= SGX535_FS_WRAP_BORDER; t++)
                for (unsigned r = 0; r <= SGX535_FS_WRAP_BORDER; r++) {
                    struct sgx535_fs_key key = volume_key(SGX535_FS_RESULT_U8X4, s, t, r);
                    key.sampler[3].padded_volume = (uint8_t)form;
                    volume_read(b);
                    CHECK(run("padded-volume-mixed", b->ir, b->n, &key, 0, seed));
                    if (dump)
                        continue;
                    CHECK(smp_count(&body, "smp3d") == 8 && smp_reads(&body) == 0 &&
                          smp_count(&body, "fdsx") == 3 && smp_count(&body, "fdsy") == 3);
                    min_i = body.instruction_count < min_i ? body.instruction_count : min_i;
                    max_i = body.instruction_count > max_i ? body.instruction_count : max_i;
                    max_t = body.temps > max_t ? body.temps : max_t;
                    if (!s && !t && !r)
                        CHECK(mixed_choice(&body, form == SGX535_FS_VOLUME_MIN_LINEAR));
                    for (unsigned q = 0; q < sizeof(steps) / sizeof(steps[0]); q++)
                        for (unsigned round = 0; round < 4; round++) {
                            float coord[4][3], colour[4][4];
                            uint32_t word[4];
                            for (unsigned k = 0; k < 3; k++) {
                                const float base =
                                    round ? volume_probe(k, 10u, seed) : 0.3f / (float)n[k];
                                for (unsigned l = 0; l < 4; l++)
                                    coord[l][k] = base + ((float)(l & 1u) * steps[q][0][k] +
                                                          (float)(l >> 1) * steps[q][1][k]) /
                                                             (float)n[k];
                            }
                            padded_volume_fixture = true;
                            CHECK(quad_run(&key, coord, word, colour));
                            padded_volume_fixture = false;
                            /* GL's rho squared from the coordinates as the quad holds them */
                            double rho2[2] = {0, 0};
                            for (unsigned k = 0; k < 3; k++)
                                for (unsigned a = 0; a < 2; a++) {
                                    const double d =
                                        ((double)coord[a ? 2 : 1][k] - (double)coord[0][k]) *
                                        (double)n[k];
                                    rho2[a] += d * d;
                                }
                            const bool magnified = fmax(rho2[0], rho2[1]) <= 1.0,
                                       linear = magnified == (form == SGX535_FS_VOLUME_MAG_LINEAR);
                            CHECK(fabs(fmax(rho2[0], rho2[1]) - 1.0) > 0.25);
                            for (unsigned l = 0; l < 4; l++) {
                                const double c[3] = {coord[l][0], coord[l][1], coord[l][2]};
                                double expected[4], near = 1.0;
                                if (linear)
                                    gl_volume_linear(3, c, expected);
                                else
                                    gl_volume_nearest(3, c, expected, &near);
                                if (near < 0x1p-12) {
                                    skipped++;
                                    continue;
                                }
                                for (unsigned k = 0; k < 4; k++)
                                    CHECK(fabs((double)colour[l][k] - expected[k]) <= 0x1p-12);
                                values[form - SGX535_FS_VOLUME_MIN_LINEAR][magnified] += 4;
                            }
                        }
                }
    if (!dump)
        printf("padded mixed: %u/%u (min linear: minified/magnified) %u/%u (mag linear) values, %u "
               "lanes on a texel edge, %u..%u instructions, <=%u temps\n",
               values[0][0], values[0][1], values[1][0], values[1][1], skipped, min_i, max_i,
               max_t);
    for (unsigned k = 0; k < 2; k++)
        CHECK(values[k][0] && values[k][1]);
    struct sgx535_fs_key invalid = volume_key(SGX535_FS_RESULT_U8X4, 0, 0, 0);
    invalid.sampler[3].padded_volume = SGX535_FS_VOLUME_MIN_LINEAR;
    invalid.sampler[3].linear = 0;
    volume_read(b);
    CHECK(sgx535_fs_compile(b->ir, b->n, &invalid, &body) == SGX535_FS_ERR_UNSUPPORTED);
    padded_linear = volume_fixture.active = false;
    const unsigned n0[3] = {9, 7, 3}, p0[3] = {16, 8, 4};
    memcpy(padded_n, n0, sizeof(n0));
    memcpy(padded_p, p0, sizeof(p0));
    texture_key = NULL;
    free(b);
}

/* ---- a mip-filtered padded volume ------------------------------------------------------ */
/* The chain the model reads for padded_volume_mip: level 0's logical N and stored P per axis
 * and the levels; a level k's words carry the marker of sampler 16 + k in word 0. */
static struct {
    unsigned n[3], p[3], levels;
} vmip;

static unsigned vmip_size(const unsigned *size, unsigned axis, unsigned level)
{
    return size[axis] >> level ? size[axis] >> level : 1u;
}

/* Level K's texel (X, Y, Z): R, G, B and A bytes from a hash of all four. */
static void vmip_texel(unsigned k, long x, long y, long z, unsigned rgba[4])
{
    uint32_t h = (uint32_t)k * 0x9e3779b1u ^ (uint32_t)x * 0x85ebca6bu ^ (uint32_t)y * 0xc2b2ae35u ^
                 (uint32_t)z * 0x27d4eb2fu;
    h ^= h >> 15, h *= 0x2c1b3c6du, h ^= h >> 12, h *= 0x297a2d39u, h ^= h >> 15;
    for (unsigned c = 0; c < 4; c++)
        rgba[c] = h >> (8u * c) & 0xffu;
}

/* A smp3d of the chain: the level its words mark, the stored texel floor(c P_k) of that level,
 * which must lie inside the logical N_k (the padding is never read); B8G8R8A8's dword. */
static uint32_t vmip_read(void *data, unsigned sampler, unsigned plane, const float c[3],
                          unsigned dim)
{
    const unsigned k = sampler - 16u;
    long at[3];
    unsigned b[4];
    (void)data, (void)plane;
    CHECK(dim == 3 && sampler >= 16u && k < vmip.levels);
    if (sampler < 16u || k >= vmip.levels)
        return 0;
    for (unsigned a = 0; a < 3; a++) {
        at[a] = (long)floorf(c[a] * (float)vmip_size(vmip.p, a, k));
        CHECK(at[a] >= 0 && at[a] < (long)vmip_size(vmip.n, a, k));
    }
    vmip_texel(k, at[0], at[1], at[2], b);
    return b[2] | b[1] << 8 | b[0] << 16 | b[3] << 24;
}

/* GL ES 2.0 3.7.7's LINEAR or NEAREST filter of level K at COORD, in double: per axis the
 * level's N_k, i0 = floor(u N_k - 1/2) (NEAREST: floor(u N_k)), the indices wrapped by WRAP
 * (REPEAT, MIRRORED_REPEAT, the hardware axes' CLAMP_TO_EDGE) and the eight corners summed with
 * their weights; *NEAR the smallest distance of a NEAREST u N_k to a texel edge. */
static void gl_vmip_level(const uint8_t *wrap, unsigned k, bool linear, const double coord[3],
                          double out[4], double *near)
{
    long index[3][2];
    double alpha[3];
    for (unsigned a = 0; a < 3; a++) {
        const long n = (long)vmip_size(vmip.n, a, k);
        const double t = coord[a] * (double)n - (linear ? 0.5 : 0.0);
        const long i0 = (long)floor(t);
        alpha[a] = linear ? t - (double)i0 : 0.0;
        if (!linear)
            *near = fmin(*near, fmin(t - floor(t), ceil(t) - t));
        for (unsigned m = 0; m < 2; m++) {
            long i = i0 + (long)m;
            if (wrap[a] == SGX535_FS_WRAP_REPEAT)
                i = (i % n + n) % n;
            else if (wrap[a] == SGX535_FS_WRAP_MIRRORED)
                i = (i % (2 * n) + 2 * n) % (2 * n), i = i < n ? i : 2 * n - 1 - i;
            else
                i = i < 0 ? 0 : i >= n ? n - 1 : i;
            index[a][m] = i;
        }
    }
    out[0] = out[1] = out[2] = out[3] = 0.0;
    for (unsigned corner = 0; corner < 8; corner++) {
        double weight = 1.0;
        unsigned rgba[4];
        for (unsigned a = 0; a < 3; a++)
            weight *= corner >> a & 1u ? alpha[a] : 1.0 - alpha[a];
        vmip_texel(k, index[0][corner & 1u], index[1][corner >> 1 & 1u], index[2][corner >> 2],
                   rgba);
        for (unsigned c = 0; c < 4; c++)
            out[c] += weight * (double)rgba[c] / 255.0;
    }
}

/* One quad of the compiled mip read on the model: COORD the S, T, R of varying 2 per pixel,
 * COLOUR the four channels the body leaves; the chain's constants as the draw binds them (the
 * level words' markers, logical sizes, 1 / P and the LOD words LOD). The read takes none of
 * the sampler's own words or VOLUME_SCALE's map. */
static bool vmip_quad(const struct sgx535_fs_key *key, float coord[4][3], float colour[4][4],
                      const float lod[4])
{
    static struct sgx535_sim sim;
    static uint32_t code[SGX535_FS_MAX_WORDS + 2u];
    struct inputs in;
    memset(&in, 0, sizeof(in));
    in.height = 64.0f;
    for (unsigned p = 0; p < 4; p++) {
        in.frag[p][3] = 1.0f;
        memcpy(in.varying[p][2], coord[p], 3 * sizeof(float));
    }
    load(&sim, key, &in);
    for (uint32_t c = 1; c < body.constant_count; c++) {
        const struct sgx535_fs_constant *k = &body.constant[c];
        const unsigned level = k->value >> 4 & 15u, word = k->value & 3u;
        switch (k->kind) {
        case SGX535_FS_CONSTANT_TEXTURE_STRIDE_LEVEL:
            CHECK(k->value >> 8 == 3u && level < vmip.levels && word < 3u);
            sim.sa[c] = word ? 0x5a000000u | level << 4 | word : 0x7e000000u | (16u + level) << 4;
            break;
        case SGX535_FS_CONSTANT_VOLUME_SCALE:
            CHECK((k->value & 3u) == 3u);
            sim.sa[c] = sgx535_sim_bits(1.0f / (float)vmip.p[k->value >> 2 & 3u]);
            break;
        case SGX535_FS_CONSTANT_LOD:
            sim.sa[c] = sgx535_sim_bits(lod[k->value & 3u]);
            break;
        case SGX535_FS_CONSTANT_TEXTURE:
        case SGX535_FS_CONSTANT_TEXTURE_DECODE:
            CHECK(false);
            break;
        }
    }
    sim.sample = vmip_read;
    memcpy(code, body.words, 8u * body.instruction_count);
    code[2u * body.instruction_count] = 0;
    code[2u * body.instruction_count + 1u] = 0xf8040140u;
    if (!sgx535_sim_run(&sim, code, body.instruction_count + 1u))
        return false;
    for (unsigned p = 0; p < 4; p++)
        for (unsigned c = 0; c < 4; c++)
            colour[p][c] = sgx535_sim_f32(sim.pixel[p].r[body.color[c].number]);
    return true;
}

/* Mip filters on padded volumes (SGX535_FS_VOLUME_MIP): 3x7x5 (3 levels, 4x8x8 stored),
 * 63x63x63 (6), 63x57x67 (7, 64x64x128) and 128x3x3 (8, 128x4x4) under the 8 GL filter pairs
 * and S, T, R wraps of {CLAMP_TO_EDGE, REPEAT, MIRRORED_REPEAT}. Each quad's lambda is GL's from
 * its coarse gradients at level 0's logical size: magnifying, in (0, 1/2) (GL's c = 0.5 for mag
 * LINEAR under NEAREST_MIPMAP_* magnifies it, c = 0 minifies), in (1/2, 1), (1, 2), (5, 6),
 * past the last level, and from R alone (a 2D rho magnifies). Each pixel against GL in double
 * (level choice, per-level N_k wraps, the blend) within 2^-12; every read inside the level's
 * logical texels; chains past 3 levels again under MAX_LOD 2.5, where GL clamps lambda and a
 * LINEAR mip filter blends levels 2 and 3 halfway. The worst form's size is pinned at 7 and 8
 * levels. */
static void padded_volume_mip(unsigned *seed)
{
    static const unsigned shapes[][7] = {{3, 7, 5, 4, 8, 8, 3},
                                         {63, 63, 63, 64, 64, 64, 6},
                                         {63, 57, 67, 64, 64, 128, 7},
                                         {128, 3, 3, 128, 4, 4, 8}};
    /* lambda of each quad and the axis its x step moves along (y steps half as far along T) */
    static const struct {
        float lambda;
        unsigned axis;
    } quads[] = {{-2.0f, 0}, {0.3f, 0}, {0.75f, 1}, {1.3f, 0},
                 {1.7f, 2},  {5.3f, 1}, {7.6f, 0},  {1.3f, 3}};
    /* the LOD words: none, and MAX_LOD 2.5 (a lambda past it blends levels 2 and 3 halfway) */
    static const float lods[2][4] = {{0.0f, -1000.0f, 1000.0f, 3.875f},
                                     {0.0f, -1000.0f, 2.5f, 3.875f}};
    /* the shader bias of each form: none, then two within the 3.875 limit */
    static const float biases[3] = {0.0f, 1.0f, -1.5f};
    struct builder *b = calloc(1, sizeof(*b));
    unsigned values = 0, skipped = 0, magnified = 0, upper = 0, blended = 0, c_sides[2] = {0, 0},
             halfway = 0, biased = 0;
    unsigned worst[2][3] = {{0, 0, 0}, {0, 0, 0}}, max_i = 0, min_i = ~0u;
    CHECK(b != NULL);
    if (!b)
        return;
    padded_linear = true;
    for (unsigned shape = 0; shape < sizeof(shapes) / sizeof(shapes[0]); shape++) {
        memcpy(vmip.n, shapes[shape], sizeof(vmip.n));
        memcpy(vmip.p, shapes[shape] + 3, sizeof(vmip.p));
        memcpy(padded_n, vmip.n, sizeof(padded_n));
        vmip.levels = shapes[shape][6];
        for (unsigned filter = 0; filter < 8; filter++)
            for (unsigned wraps = 0, form = 0; wraps < 27;
                 form = (form + 1u) % 3u, wraps += !form) {
                /* texture3D's bias on the 63^3 chain under 3 wraps */
                if (form && (shape != 1 || wraps % 13u))
                    continue;
                const float bias = biases[form];
                const unsigned w[3] = {wraps % 3u, wraps / 3u % 3u, wraps / 9u};
                const bool min_linear = filter & SGX535_FS_VOLUME_FILTER_MIN_LINEAR,
                           mag_linear = filter & SGX535_FS_VOLUME_FILTER_MAG_LINEAR,
                           mip_linear = filter & SGX535_FS_VOLUME_FILTER_MIP_LINEAR;
                struct sgx535_fs_key key = volume_key(SGX535_FS_RESULT_U8X4, w[0], w[1], w[2]);
                key.sampler[3].padded_volume = SGX535_FS_VOLUME_MIP;
                key.sampler[3].volume_levels = (uint8_t)vmip.levels;
                key.sampler[3].volume_filter = (uint8_t)filter;
                volume_read_bias(b, bias);
                CHECK(run(bias != 0.0f ? "padded-volume-mip-bias" : "padded-volume-mip", b->ir,
                          b->n, &key, 0, seed));
                if (dump)
                    continue;
                const unsigned reads = mip_linear ? 2u : 1u;
                CHECK(smp_count(&body, "smp3d") == 8u * reads && smp_reads(&body) == 0 &&
                      smp_count(&body, "fdsx") == 3 && smp_count(&body, "fdsy") == 3);
                (void)depth_chain_state(&body, 8u * reads, false);
                biased += bias != 0.0f;
                min_i = bias != 0.0f || body.instruction_count >= min_i ? min_i
                                                                        : body.instruction_count;
                max_i = bias != 0.0f || body.instruction_count <= max_i ? max_i
                                                                        : body.instruction_count;
                if (filter == 7 && wraps == 26 && vmip.levels >= 7) {
                    unsigned *pin = worst[vmip.levels - 7u];
                    pin[0] = body.instruction_count, pin[1] = body.temps,
                    pin[2] = body.constant_count;
                }
                const double c = mag_linear && !min_linear ? 0.5 : 0.0;
                for (unsigned q = 0; q < sizeof(quads) / sizeof(quads[0]); q++)
                    for (unsigned round = 0; round < 3; round++) {
                        float coord[4][3], colour[4][4];
                        const float step = exp2f(quads[q].lambda);
                        for (unsigned k = 0; k < 3; k++) {
                            const float base =
                                round ? (float)(rnd(seed) % 1801 - 400) / 1000.0f : 0.37f;
                            /* axis 3: R alone, the x step along R and no y step */
                            for (unsigned l = 0; l < 4; l++) {
                                const float x = (l & 1u) &&
                                                        (quads[q].axis == 3 ? 2u : quads[q].axis) ==
                                                            k
                                                    ? step
                                                    : 0.0f,
                                            y = (l >> 1) && k == 1 && quads[q].axis < 3
                                                    ? step * 0.5f
                                                    : 0.0f;
                                coord[l][k] = base + (x + y) / (float)vmip.n[k];
                            }
                        }
                        /* MAX_LOD 2.5 on chains past 3 levels, under three of the wraps */
                        for (unsigned limit = 0;
                             limit < (vmip.levels > 3u && wraps % 13u == 0 ? 2u : 1u); limit++) {
                            CHECK(vmip_quad(&key, coord, colour, lods[limit]));
                            double rho2[2] = {0, 0};
                            for (unsigned k = 0; k < 3; k++)
                                for (unsigned a = 0; a < 2; a++) {
                                    const double d =
                                        ((double)coord[a ? 2 : 1][k] - (double)coord[0][k]) *
                                        (double)vmip.n[k];
                                    rho2[a] += d * d;
                                }
                            const double rho_lambda =
                                0.5 * log2(fmax(fmax(rho2[0], rho2[1]), 0x1p-30));
                            const double lambda =
                                fmin(rho_lambda + (double)bias, (double)lods[limit][2]);
                            const bool mag = lambda <= c;
                            const unsigned last = vmip.levels - 1u;
                            unsigned d[2] = {0, 0};
                            double f = 0.0;
                            if (!mag && !mip_linear)
                                d[0] = d[1] = lambda <= 0.5 ? 0u
                                              : ceil(lambda + 0.5) - 1.0 >= (double)last
                                                  ? last
                                                  : (unsigned)(ceil(lambda + 0.5) - 1.0);
                            else if (!mag && lambda >= (double)last)
                                d[0] = d[1] = last;
                            else if (!mag)
                                d[0] = (unsigned)floor(lambda), d[1] = d[0] + 1u,
                                f = lambda - floor(lambda);
                            CHECK(fabs(rho_lambda - quads[q].lambda) < 0.01);
                            halfway += limit && d[0] == 2u && d[1] == 3u && f == 0.5;
                            if (quads[q].lambda == (float)0.3f && bias == 0.0f)
                                c_sides[c > 0] += mag == (c > 0);
                            magnified += mag, upper += d[0] > 0, blended += f > 0;
                            for (unsigned l = 0; l < 4; l++) {
                                const double at[3] = {coord[l][0], coord[l][1], coord[l][2]};
                                double level[2][4], near = 1.0;
                                for (unsigned j = 0; j < 2; j++)
                                    gl_vmip_level(key.sampler[3].wrap, d[j],
                                                  mag ? mag_linear : min_linear, at, level[j],
                                                  &near);
                                if (near < 0x1p-12) {
                                    skipped++;
                                    continue;
                                }
                                for (unsigned k = 0; k < 4; k++) {
                                    const double want =
                                        level[0][k] + (level[1][k] - level[0][k]) * f;
                                    CHECK(fabs((double)colour[l][k] - want) <= 0x1p-12);
                                    values++;
                                }
                            }
                        }
                    }
            }
    }
    if (!dump)
        printf(
            "padded mip: %u values (%u magnified, %u upper-level, %u blended quads; c sides "
            "%u/%u; %u at MAX_LOD 2.5), %u lanes on a texel edge, %u..%u instructions; worst form "
            "7 levels %u "
            "instructions %u temps %u SA, 8 levels %u, %u, %u\n",
            values, magnified, upper, blended, c_sides[0], c_sides[1], halfway, skipped, min_i,
            max_i, worst[0][0], worst[0][1], worst[0][2], worst[1][0], worst[1][1], worst[1][2]);
    CHECK(magnified && upper && blended && c_sides[0] && c_sides[1] && (dump || halfway));
    CHECK(dump || biased == 2u * 8u * 3u);
    /* the pinned size of LINEAR_MIPMAP_LINEAR / LINEAR under MIRRORED_REPEAT^3 (instructions,
     * temporaries, SA words) at 7 and 8 levels, and the largest form's; the draw guard charges a
     * target's pixels times the instructions times 11/4 (the measured rate; loop_job_split in
     * test_vertex_elements.c): a 256 x 256 one fits a draw's budget, a 1024 x 600 one does not */
    CHECK(dump || (worst[0][0] == 790 && worst[0][1] == 50 && worst[0][2] == 41 &&
                   worst[1][0] == 802 && worst[1][1] == 50 && worst[1][2] == 45 && max_i == 803));
    CHECK(dump || (UINT64_C(65536) * max_i * 11 / 4 <= SGX535_LOOP_BUDGET &&
                   UINT64_C(614400) * max_i * 11 / 4 > SGX535_LOOP_BUDGET));
    /* refused: a border, a LOD read, inside flow, no or too many levels */
    for (unsigned kase = 0; kase < 4; kase++) {
        struct sgx535_fs_key key = volume_key(SGX535_FS_RESULT_U8X4, 0, 0, 0);
        key.sampler[3].padded_volume = SGX535_FS_VOLUME_MIP;
        key.sampler[3].volume_levels = kase == 2 ? 0 : kase == 3 ? 9 : 3;
        key.sampler[3].wrap[0] = kase == 0 ? SGX535_FS_WRAP_BORDER : 0;
        const uint16_t tex = volume_read(b);
        if (kase == 1) {
            b->ir[tex].comp = SGX535_FS_TEX_LOD;
            b->ir[tex].src[3] = b->ir[tex].src[0];
        }
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED);
    }
    padded_linear = false;
    const unsigned n0[3] = {9, 7, 3};
    memcpy(padded_n, n0, sizeof(n0));
    texture_key = NULL;
    free(b);
}

/* A one-plane volume filtered trilinearly in USE, in every wrap of S and T and the R wraps a
 * linear volume takes (the hardware's, BORDER, GL_CLAMP): eight reads of three coordinates and
 * no LOD, the interpreter's and the model's bytes agree. The planes of a float volume are not
 * read as slices: those keys keep their refusal. */
static void volume_linear_in_use(unsigned *seed)
{
    static const uint8_t results[] = {SGX535_FS_RESULT_U8X4, SGX535_FS_RESULT_U8,
                                      SGX535_FS_RESULT_U88};
    static const uint8_t float_results[] = {SGX535_FS_RESULT_F16X4, SGX535_FS_RESULT_F32X4};
    static const uint8_t r_wraps[] = {SGX535_FS_WRAP_HW, SGX535_FS_WRAP_BORDER,
                                      SGX535_FS_WRAP_CLAMP};
    struct builder *b = calloc(1, sizeof(*b));
    unsigned count[2][2] = {{~0u, 0}, {~0u, 0}}, temps[2][2] = {{~0u, 0}, {~0u, 0}},
             constants[2][2] = {{~0u, 0}, {~0u, 0}};
    CHECK(b != NULL);
    if (!b)
        return;
    volume_fixture.active = true, volume_fixture.size = 64, volume_fixture.depth = 16;
    for (unsigned c = 0; c < sizeof(results); c++)
        for (unsigned s = 0; s <= SGX535_FS_WRAP_CLAMP; s++)
            for (unsigned t = 0; t <= SGX535_FS_WRAP_CLAMP; t++)
                for (unsigned r = 0; r < sizeof(r_wraps); r++) {
                    struct sgx535_fs_key key = volume_key(results[c], s, t, r_wraps[r]);
                    const bool bordered = s >= SGX535_FS_WRAP_BORDER ||
                                          t >= SGX535_FS_WRAP_BORDER ||
                                          r_wraps[r] >= SGX535_FS_WRAP_BORDER;
                    char name[64];
                    volume_read(b);
                    snprintf(name, sizeof(name), "volume-linear-%u-%u-%u-%u", c, s, t, r);
                    CHECK(run(name, b->ir, b->n, &key, 16, seed));
                    CHECK(smp_count(&body, "smp3d") == 8 && smp_reads(&body) == 0 &&
                          smp_count(&body, "smp3dbias") + smp_count(&body, "smp3dreplace") +
                                  smp_count(&body, "smp3dgrad") ==
                              0);
                    if (c)
                        continue;
                    count[bordered][0] = body.instruction_count < count[bordered][0]
                                             ? body.instruction_count
                                             : count[bordered][0];
                    count[bordered][1] = body.instruction_count > count[bordered][1]
                                             ? body.instruction_count
                                             : count[bordered][1];
                    temps[bordered][0] =
                        body.temps < temps[bordered][0] ? body.temps : temps[bordered][0];
                    temps[bordered][1] =
                        body.temps > temps[bordered][1] ? body.temps : temps[bordered][1];
                    constants[bordered][0] = body.constant_count < constants[bordered][0]
                                                 ? body.constant_count
                                                 : constants[bordered][0];
                    constants[bordered][1] = body.constant_count > constants[bordered][1]
                                                 ? body.constant_count
                                                 : constants[bordered][1];
                }
    if (!dump)
        printf("volume bilinear RGBA8: %u..%u instructions, %u..%u temporaries and %u..%u SA, "
               "bordered %u..%u, %u..%u and %u..%u\n",
               count[0][0], count[0][1], temps[0][0], temps[0][1], constants[0][0], constants[0][1],
               count[1][0], count[1][1], temps[1][0], temps[1][1], constants[1][0],
               constants[1][1]);
    /* two and four planes keep the refusal of a bilinear read other than 2D */
    for (unsigned c = 0; c < sizeof(float_results); c++)
        for (unsigned s = 0; s <= SGX535_FS_WRAP_CLAMP; s += 3)
            for (unsigned r = 0; r < sizeof(r_wraps); r++) {
                struct sgx535_fs_key key = volume_key(float_results[c], s, s, r_wraps[r]);
                volume_read(b);
                CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_UNSUPPORTED &&
                      body.reason && !strcmp(body.reason, "a bilinear read other than 2D"));
            }
    /* the third axis of a linear volume repeats in the hardware only */
    for (unsigned mode = SGX535_FS_WRAP_REPEAT; mode <= SGX535_FS_WRAP_MIRRORED; mode++) {
        struct sgx535_fs_key key = volume_key(SGX535_FS_RESULT_U8X4, 0, 0, mode);
        volume_read(b);
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_ARGUMENT);
    }
    /* a read that does not fit its temporaries fails by that name, at the read, in both forms */
    unsigned room[2];
    for (unsigned bordered = 0; bordered < 2; bordered++) {
        struct sgx535_fs_key key =
            volume_key(SGX535_FS_RESULT_U8X4, SGX535_FS_WRAP_REPEAT, SGX535_FS_WRAP_REPEAT,
                       bordered ? SGX535_FS_WRAP_BORDER : SGX535_FS_WRAP_HW);
        uint16_t tex;
        unsigned live = 0;
        if (bordered)
            key.sampler[3].wrap[0] = key.sampler[3].wrap[1] = SGX535_FS_WRAP_BORDER;
        while (live < 64 && read_over_live(b, &key, 3, live, &tex) == SGX535_FS_OK)
            live++;
        CHECK(live < 64 && read_over_live(b, &key, 3, live, &tex) == SGX535_FS_ERR_LIMIT &&
              body.reason && !strcmp(body.reason, "temporaries") && body.failed_at == tex);
        room[bordered] = live;
    }
    if (!dump)
        printf("volume bilinear RGBA8: %u live values fit beside the read, %u bordered\n", room[0],
               room[1]);
    CHECK(room[1] < room[0]);
    volume_fixture.active = false;
    texture_key = NULL;
    free(b);
}

/* The compiled trilinear read against GL: gl_volume_linear's double, the interpreter's
 * trilinear() and the colour floats the body leaves on the model agree to 2^-12, in every wrap
 * of the sweep, at the edge values of each axis and at random coordinates, on a 64 x 64 x 16
 * volume (a depth of its own catches swapped axes). */
static void volume_linear_oracle(unsigned *seed)
{
    static const uint8_t results[] = {SGX535_FS_RESULT_U8X4, SGX535_FS_RESULT_U8,
                                      SGX535_FS_RESULT_U88};
    static const uint8_t r_wraps[] = {SGX535_FS_WRAP_HW, SGX535_FS_WRAP_BORDER,
                                      SGX535_FS_WRAP_CLAMP};
    struct builder *b = calloc(1, sizeof(*b));
    unsigned compared = 0;
    float worst = 0.0f;
    CHECK(b != NULL);
    if (!b || dump) {
        free(b);
        return;
    }
    volume_fixture.active = true, volume_fixture.size = 64, volume_fixture.depth = 16;
    for (unsigned c = 0; c < sizeof(results); c++)
        for (unsigned s = 0; s <= SGX535_FS_WRAP_CLAMP; s++)
            for (unsigned t = 0; t <= SGX535_FS_WRAP_CLAMP; t++)
                for (unsigned r = 0; r < sizeof(r_wraps); r++) {
                    struct sgx535_fs_key key = volume_key(results[c], s, t, r_wraps[r]);
                    char name[64];
                    volume_read(b);
                    snprintf(name, sizeof(name), "volume-oracle-%u-%u-%u-%u", c, s, t, r);
                    if (!run(name, b->ir, b->n, &key, 1, seed)) {
                        CHECK(false);
                        continue;
                    }
                    /* every edge combination (6 x 6 x 10), then 24 quads of random ones */
                    for (unsigned quad = 0; quad < 90u + 24u; quad++) {
                        float coord[4][3], colour[4][4];
                        uint32_t word[4];
                        for (unsigned p = 0; p < 4; p++) {
                            const unsigned n = quad * 4u + p;
                            coord[p][0] = volume_probe(0, quad < 90u ? n % 6u : 6u, seed);
                            coord[p][1] = volume_probe(1, quad < 90u ? n / 6u % 6u : 6u, seed);
                            coord[p][2] = volume_probe(2, quad < 90u ? n / 36u % 10u : 10u, seed);
                        }
                        CHECK(quad_run(&key, coord, word, colour));
                        for (unsigned p = 0; p < 4; p++) {
                            const double at[3] = {coord[p][0], coord[p][1], coord[p][2]};
                            float mirror[4], weight[2];
                            double want[4];
                            gl_volume_linear(3, at, want);
                            trilinear(3, coord[p], mirror, weight);
                            for (unsigned ch = 0; ch < 4; ch++) {
                                const float through = mirror[ch] + weight[1] * border_value(3, ch),
                                            d1 = fabsf(through - (float)want[ch]),
                                            d2 = fabsf(colour[p][ch] - (float)want[ch]);
                                CHECK(d1 <= 0x1p-12f && d2 <= 0x1p-12f);
                                worst = fmaxf(worst, fmaxf(d1, d2));
                                compared++;
                            }
                        }
                    }
                }
    printf("volume trilinear: %u values against GL, largest difference %g\n", compared,
           (double)worst);
    volume_fixture.active = false;
    texture_key = NULL;
    free(b);
}

/* texwrap 3D GL_RGBA8 [proj] bordercolor, rewritten from GL: a tile of 28 x 28 probes at the
 * centres of the texels -10..17 of an 8 x 8 x 8 volume whose slices are the same image,
 * r = 1/2 (projected: 1.15 / 2.3), expected by texwrap's rule of the texel (X, Y) of z = 0:
 * CLAMP_TO_BORDER reads the border colour outside the image on either axis; GL_CLAMP under
 * LINEAR mixes it by 1/2 (one axis outside) or 3/4 (both) over the edge texel. The test accepts
 * a byte within 10 of (unsigned char)(255.1 x expected) for a bilinear read. */
static void texwrap_volume_rows(unsigned *seed)
{
    static const struct {
        uint8_t wrap, linear;
    } rows[] = {{SGX535_FS_WRAP_BORDER, 0}, {SGX535_FS_WRAP_BORDER, 1}, {SGX535_FS_WRAP_CLAMP, 1}};
    static const float border[4] = {0.1f, 0.9f, 0.5f, 0.8f}, mix[3] = {0.0f, 0.5f, 0.75f};
    struct builder *b = calloc(1, sizeof(*b));
    unsigned probes = 0, worst = 0;
    CHECK(b != NULL);
    if (!b || dump) {
        free(b);
        return;
    }
    volume_fixture.active = volume_fixture.piglit = true;
    volume_fixture.size = volume_fixture.depth = 8;
    for (unsigned row = 0; row < sizeof(rows) / sizeof(rows[0]); row++)
        for (unsigned proj = 0; proj < 2; proj++) {
            struct sgx535_fs_key key =
                volume_key(SGX535_FS_RESULT_U8X4, rows[row].wrap, rows[row].wrap, rows[row].wrap);
            const float r = proj ? 1.15f / 2.3f : 0.5f;
            char name[64];
            key.sampler[3].linear = rows[row].linear;
            volume_read(b);
            snprintf(name, sizeof(name), "texwrap-volume-%u-%u", row, proj);
            if (!run(name, b->ir, b->n, &key, 1, seed)) {
                CHECK(false);
                continue;
            }
            for (unsigned quad = 0; quad < 28u * 28u / 4u; quad++) {
                float coord[4][3], colour[4][4];
                uint32_t word[4];
                for (unsigned p = 0; p < 4; p++) {
                    const unsigned n = quad * 4u + p;
                    coord[p][0] = ((float)(n % 28u) - 9.5f) / 8.0f;
                    coord[p][1] = ((float)(n / 28u) - 9.5f) / 8.0f;
                    coord[p][2] = r;
                }
                CHECK(quad_run(&key, coord, word, colour));
                for (unsigned p = 0; p < 4; p++) {
                    const int x = (int)(quad * 4u + p) % 28 - 10,
                              y = (int)(quad * 4u + p) / 28 - 10;
                    const unsigned outside = (unsigned)((x < 0 || x > 7) + (y < 0 || y > 7));
                    const float factor = rows[row].wrap == SGX535_FS_WRAP_BORDER
                                             ? (outside ? 1.0f : 0.0f)
                                             : mix[outside];
                    float texel[4];
                    texwrap_texel((unsigned)(x < 0   ? 0
                                             : x > 7 ? 7
                                                     : x),
                                  (unsigned)(y < 0   ? 0
                                             : y > 7 ? 7
                                                     : y),
                                  texel);
                    for (unsigned c = 0; c < 4; c++) {
                        const unsigned shift = 8u * (unsigned)"\2\1\0\3"[c];
                        const int expected =
                                      (int)((border[c] * factor + texel[c] * (1.0f - factor)) *
                                            255.1f),
                                  got = (int)(word[p] >> shift & 0xffu),
                                  d = got > expected ? got - expected : expected - got;
                        CHECK(d <= 10);
                        worst = (unsigned)d > worst ? (unsigned)d : worst;
                        probes++;
                    }
                }
            }
        }
    printf("texwrap 3D rows: %u values within 10 of texwrap's expectation, largest difference %u\n",
           probes, worst);
    volume_fixture.active = volume_fixture.piglit = false;
    texture_key = NULL;

    free(b);
}

/* Host feasibility fixture: 128x128x128 raw view, selected z=64. */
static void fbo3d_compile_probe(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {0};
    static const struct sgx535_fs_epilogue_key ek = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                     .colormask = 15};
    CHECK(b != NULL);
    if (!b)
        return;
    uint16_t fx = add(b, I(.op = SGX535_FS_SYSTEM, .index = SGX535_FS_FRAG_X));
    uint16_t fy = add(b, I(.op = SGX535_FS_SYSTEM, .index = SGX535_FS_FRAG_Y));
    uint16_t x = op2(b, SGX535_FS_ADD, fx,
                     op2(b, SGX535_FS_MUL, op1(b, SGX535_FS_FRACT, fx), constf(b, -1)));
    uint16_t y = op2(b, SGX535_FS_ADD, constf(b, 1024), op2(b, SGX535_FS_MUL, fy, constf(b, -1)));
    y = op2(b, SGX535_FS_ADD, y, op2(b, SGX535_FS_MUL, op1(b, SGX535_FS_FRACT, y), constf(b, -1)));
    uint16_t q = add(b, I(.op = SGX535_FS_MAD, .src = {y, constf(b, 2048), x}));
    uint16_t axis[3] = {constf(b, 0), constf(b, 0), constf(b, 0)};
    for (int bit = 20; bit >= 0; --bit) {
        unsigned a = bit % 3 == 0 ? 1 : bit % 3 == 1 ? 0 : 2;
        uint16_t flag = op2(b, SGX535_FS_SGE, q, constf(b, (float)(1u << bit)));
        q = add(b, I(.op = SGX535_FS_MAD, .src = {flag, constf(b, -(float)(1u << bit)), q}));
        axis[a] = add(
            b, I(.op = SGX535_FS_MAD, .src = {flag, constf(b, (float)(1u << (bit / 3))), axis[a]}));
    }
    uint16_t bad = op2(b, SGX535_FS_SNE, axis[2], constf(b, 64));
    bad = op2(b, SGX535_FS_MAX, bad, op2(b, SGX535_FS_SGE, axis[0], constf(b, 127)));
    bad = op2(b, SGX535_FS_MAX, bad, op2(b, SGX535_FS_SGE, axis[1], constf(b, 127)));
    add(b, I(.op = SGX535_FS_KILL, .src = {bad}));
    x = op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_ADD, axis[0], constf(b, .5f)),
            constf(b, 1.0f / 127));
    y = op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_ADD, axis[1], constf(b, .5f)),
            constf(b, 1.0f / 127));
    uint16_t tex = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {x, y}));
    uint16_t c[4];
    for (unsigned k = 0; k < 4; ++k)
        c[k] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex}));
    outputs(b, c[0], c[1], c[2], c[3]);
    enum sgx535_fs_status st = sgx535_fs_compile(b->ir, b->n, &key, &body);
    printf("fbo3d probe IR=%u compile=%d failed=%u reason=%s body=%u temps=%u SA=%u\n", b->n, st,
           body.failed_at, body.reason ? body.reason : "none", body.instruction_count, body.temps,
           body.constant_count);
    CHECK(st == SGX535_FS_OK);
    if (st == SGX535_FS_OK) {
        st = sgx535_fs_link(&body, &ek, &variant);
        printf("fbo3d probe link=%d words=%u temps=%u SA=%u reason=%s\n", st,
               variant.instruction_count, variant.temps, variant.constant_count,
               variant.reason ? variant.reason : "none");
        CHECK(st == SGX535_FS_OK);
        if (st == SGX535_FS_OK) {
            unsigned seed = 8123, passed = 0, discarded = 0;
            texture_key = &key;
            for (unsigned round = 0; round < 1000; ++round) {
                struct inputs in = {.height = 1024, .ysign = -1};
                struct sgx535_sim sim;
                bool killed[4] = {false, false, false, false};
                uint32_t expected[4];
                for (unsigned p = 0; p < 4; ++p) {
                    unsigned xx = (unsigned)rnd(&seed) & 127u;
                    unsigned yy = (unsigned)rnd(&seed) & 127u;
                    unsigned zz = p == 0 ? 64 : ((unsigned)rnd(&seed) & 127u);
                    unsigned qvalue = 0;
                    for (unsigned bit = 0; bit < 7; ++bit)
                        qvalue |= ((yy >> bit) & 1u) << (3u * bit) |
                                  ((xx >> bit) & 1u) << (3u * bit + 1u) |
                                  ((zz >> bit) & 1u) << (3u * bit + 2u);
                    in.frag[p][0] = (float)(qvalue % 2048u) + .5f;
                    in.frag[p][1] = (float)(qvalue / 2048u) + .5f;
                }
                CHECK(interpret(b->ir, b->n, &in, expected, killed));
                load(&sim, &key, &in);
                CHECK(sgx535_sim_run(&sim, variant.words,
                                     variant.phase2 ? variant.phase2 : variant.instruction_count));
                if (variant.phase2)
                    CHECK(sgx535_sim_run(&sim, variant.words + 2u * variant.phase2,
                                         variant.instruction_count - variant.phase2));
                for (unsigned p = 0; p < 4; ++p) {
                    CHECK(sim.pixel[p].discarded == killed[p]);
                    if (killed[p]) {
                        ++discarded;
                        continue;
                    }
                    ++passed;
                    CHECK(sim.pixel[p].o[0] == expected[p]);
                }
            }
            printf("fbo3d probe: %u kept, %u discarded model comparisons\n", passed, discarded);
            texture_key = NULL;
        }
    }
    free(b);
}

static uint32_t fbo3d_constant_texel(void *data, unsigned sampler, unsigned plane,
                                     const float coord[3], unsigned dim)
{
    (void)sampler;
    (void)plane;
    (void)coord;
    (void)dim;
    return *(const uint32_t *)data;
}

static void fbo3d_raw_load_probe(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {0};
    static const struct sgx535_fs_epilogue_key ek = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                     .colormask = 15};
    CHECK(b != NULL);
    if (!b)
        return;
    uint16_t fx = add(b, I(.op = SGX535_FS_SYSTEM, .index = SGX535_FS_FRAG_X));
    uint16_t fy = add(b, I(.op = SGX535_FS_SYSTEM, .index = SGX535_FS_FRAG_Y));
    uint16_t x = op2(b, SGX535_FS_ADD, fx,
                     op2(b, SGX535_FS_MUL, op1(b, SGX535_FS_FRACT, fx), constf(b, -1)));
    uint16_t y = op2(b, SGX535_FS_ADD, constf(b, 1024), op2(b, SGX535_FS_MUL, fy, constf(b, -1)));
    y = op2(b, SGX535_FS_ADD, y, op2(b, SGX535_FS_MUL, op1(b, SGX535_FS_FRACT, y), constf(b, -1)));
    uint16_t q = add(b, I(.op = SGX535_FS_MAD, .src = {y, constf(b, 2048), x}));
    uint16_t axis[3] = {constf(b, 0), constf(b, 0), constf(b, 0)};
    for (int bit = 20; bit >= 0; --bit) {
        unsigned a = bit % 3 == 0 ? 1 : bit % 3 == 1 ? 0 : 2;
        uint16_t flag = op2(b, SGX535_FS_SGE, q, constf(b, (float)(1u << bit)));
        q = add(b, I(.op = SGX535_FS_MAD, .src = {flag, constf(b, -(float)(1u << bit)), q}));
        axis[a] = add(
            b, I(.op = SGX535_FS_MAD, .src = {flag, constf(b, (float)(1u << (bit / 3))), axis[a]}));
    }
    x = op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_ADD, axis[0], constf(b, .5f)),
            constf(b, 1.0f / 128));
    y = op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_ADD, axis[1], constf(b, .5f)),
            constf(b, 1.0f / 128));
    uint16_t z = op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_ADD, axis[2], constf(b, .5f)),
                     constf(b, 1.0f / 128));
    uint16_t tex = add(b, I(.op = SGX535_FS_TEX, .dim = 3, .src = {x, y, z}));
    uint16_t c[4];
    for (unsigned k = 0; k < 4; ++k)
        c[k] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex}));
    outputs(b, c[0], c[1], c[2], c[3]);
    enum sgx535_fs_status st = sgx535_fs_compile(b->ir, b->n, &key, &body);
    printf("fbo3d raw 3D load IR=%u compile=%d failed=%u reason=%s body=%u temps=%u SA=%u\n", b->n,
           st, body.failed_at, body.reason ? body.reason : "none", body.instruction_count,
           body.temps, body.constant_count);
    CHECK(st == SGX535_FS_OK);
    if (st == SGX535_FS_OK) {
        st = sgx535_fs_link(&body, &ek, &variant);
        printf("fbo3d raw 3D load link=%d words=%u temps=%u SA=%u reason=%s\n", st,
               variant.instruction_count, variant.temps, variant.constant_count,
               variant.reason ? variant.reason : "none");
        CHECK(st == SGX535_FS_OK);
        if (st == SGX535_FS_OK) {
            unsigned seed = 8123, passed = 0, discarded = 0;
            texture_key = &key;
            for (unsigned round = 0; round < 1000; ++round) {
                struct inputs in = {.height = 1024, .ysign = -1};
                struct sgx535_sim sim;
                bool killed[4] = {false, false, false, false};
                uint32_t expected[4];
                for (unsigned p = 0; p < 4; ++p) {
                    unsigned xx = (unsigned)rnd(&seed) & 127u;
                    unsigned yy = (unsigned)rnd(&seed) & 127u;
                    unsigned zz = p == 0 ? 64 : ((unsigned)rnd(&seed) & 127u);
                    unsigned qvalue = 0;
                    for (unsigned bit = 0; bit < 7; ++bit)
                        qvalue |= ((yy >> bit) & 1u) << (3u * bit) |
                                  ((xx >> bit) & 1u) << (3u * bit + 1u) |
                                  ((zz >> bit) & 1u) << (3u * bit + 2u);
                    in.frag[p][0] = (float)(qvalue % 2048u) + .5f;
                    in.frag[p][1] = (float)(qvalue / 2048u) + .5f;
                }
                CHECK(interpret(b->ir, b->n, &in, expected, killed));
                load(&sim, &key, &in);
                CHECK(sgx535_sim_run(&sim, variant.words,
                                     variant.phase2 ? variant.phase2 : variant.instruction_count));
                if (variant.phase2)
                    CHECK(sgx535_sim_run(&sim, variant.words + 2u * variant.phase2,
                                         variant.instruction_count - variant.phase2));
                for (unsigned p = 0; p < 4; ++p) {
                    CHECK(sim.pixel[p].discarded == killed[p]);
                    if (killed[p]) {
                        ++discarded;
                        continue;
                    }
                    ++passed;
                    CHECK(sim.pixel[p].o[0] == expected[p]);
                }
            }
            printf("fbo3d raw 3D load: %u kept, %u discarded model comparisons\n", passed,
                   discarded);
            for (unsigned byte = 0; byte < 256; ++byte) {
                struct inputs in = {.height = 1024, .ysign = -1};
                struct sgx535_sim sim;
                uint32_t color = byte << 24 | ((byte * 31u) & 255u) << 16 |
                                 ((byte * 73u) & 255u) << 8 | ((byte * 151u) & 255u);
                for (unsigned p = 0; p < 4; ++p)
                    in.frag[p][0] = in.frag[p][1] = .5f;
                load(&sim, &key, &in);
                sim.sample = fbo3d_constant_texel;
                sim.sample_data = &color;
                CHECK(sgx535_sim_run(&sim, variant.words, variant.instruction_count));
                for (unsigned p = 0; p < 4; ++p)
                    CHECK(sim.pixel[p].o[0] == color);
            }
            puts("fbo3d raw 3D load: 256 complete BGRA byte patterns roundtrip in model");
            texture_key = NULL;
        }
    }
    free(b);
}

/* One-level physical 3D nearest load, including its coordinate scaling. */
static void fbo3d_load_probe(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {.varying = {{SGX535_FS_SMOOTH, 2, 0}}};
    static const struct sgx535_fs_epilogue_key ek = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                     .colormask = 15};
    CHECK(b != NULL);
    if (!b)
        return;
    uint16_t cx = add(b, I(.op = SGX535_FS_INPUT, .comp = 0));
    uint16_t cy = add(b, I(.op = SGX535_FS_INPUT, .comp = 1));
    cx = op2(b, SGX535_FS_MUL, cx, constf(b, 127.0f / 128.0f));
    cy = op2(b, SGX535_FS_MUL, cy, constf(b, 127.0f / 128.0f));
    uint16_t cz = constf(b, 64.5f / 128.0f);
    uint16_t tex = add(b, I(.op = SGX535_FS_TEX, .dim = 3, .src = {cx, cy, cz}));
    uint16_t c[4];
    for (unsigned k = 0; k < 4; ++k)
        c[k] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex}));
    outputs(b, c[0], c[1], c[2], c[3]);
    enum sgx535_fs_status st = sgx535_fs_compile(b->ir, b->n, &key, &body);
    CHECK(st == SGX535_FS_OK);
    if (st == SGX535_FS_OK) {
        st = sgx535_fs_link(&body, &ek, &variant);
        CHECK(st == SGX535_FS_OK);
        printf("fbo3d 3D load probe: compile/link=%d instructions=%u temps=%u SA=%u\n", st,
               variant.instruction_count, variant.temps, variant.constant_count);
    }
    free(b);
}

static void fbo3d_compile_sweep(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = {0};
    static const struct sgx535_fs_epilogue_key ek = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                     .colormask = 15};
    unsigned max_words = 0, max_temps = 0, max_sa = 0;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned xb = 0; xb <= 7; ++xb)
        for (unsigned yb = 0; yb <= 7; ++yb)
            for (unsigned zb = 0; zb <= 7; ++zb)
                for (unsigned preserve = 0; preserve < 2; ++preserve) {
                    unsigned axes[21], offsets[21], count = 0;
                    unsigned n = 1u << (xb + yb + zb), w = n < 2048 ? n : 2048, h = n / w;
                    unsigned pw = 1u << xb, ph = 1u << yb, pd = 1u << zb;
                    unsigned lw = pw > 1 ? pw - 1 : 1, lh = ph > 1 ? ph - 1 : 1,
                             lz = pd > 1 ? pd - 1 : 1;
                    for (unsigned bit = 0; bit < 7; ++bit) {
                        if (bit < yb)
                            axes[count] = 1, offsets[count++] = bit;
                        if (bit < xb)
                            axes[count] = 0, offsets[count++] = bit;
                        if (bit < zb)
                            axes[count] = 2, offsets[count++] = bit;
                    }
                    b->n = 0;
                    uint16_t fx = add(b, I(.op = SGX535_FS_SYSTEM, .index = SGX535_FS_FRAG_X));
                    uint16_t fy = add(b, I(.op = SGX535_FS_SYSTEM, .index = SGX535_FS_FRAG_Y));
                    uint16_t x =
                        op2(b, SGX535_FS_ADD, fx,
                            op2(b, SGX535_FS_MUL, op1(b, SGX535_FS_FRACT, fx), constf(b, -1)));
                    uint16_t y = op2(b, SGX535_FS_ADD, constf(b, (float)h),
                                     op2(b, SGX535_FS_MUL, fy, constf(b, -1)));
                    y = op2(b, SGX535_FS_ADD, y,
                            op2(b, SGX535_FS_MUL, op1(b, SGX535_FS_FRACT, y), constf(b, -1)));
                    uint16_t q = add(b, I(.op = SGX535_FS_MAD, .src = {y, constf(b, (float)w), x}));
                    uint16_t axis[3] = {constf(b, 0), constf(b, 0), constf(b, 0)};
                    for (unsigned bit = count; bit-- > 0;) {
                        uint16_t flag = op2(b, SGX535_FS_SGE, q, constf(b, (float)(1u << bit)));
                        q = add(b, I(.op = SGX535_FS_MAD,
                                     .src = {flag, constf(b, -(float)(1u << bit)), q}));
                        unsigned a = axes[bit];
                        axis[a] = add(
                            b, I(.op = SGX535_FS_MAD,
                                 .src = {flag, constf(b, (float)(1u << offsets[bit])), axis[a]}));
                    }
                    if (!preserve) {
                        uint16_t bad = op2(b, SGX535_FS_SNE, axis[2], constf(b, (float)(lz / 2)));
                        bad = op2(b, SGX535_FS_MAX, bad,
                                  op2(b, SGX535_FS_SGE, axis[0], constf(b, (float)lw)));
                        bad = op2(b, SGX535_FS_MAX, bad,
                                  op2(b, SGX535_FS_SGE, axis[1], constf(b, (float)lh)));
                        add(b, I(.op = SGX535_FS_KILL, .src = {bad}));
                    }
                    x = op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_ADD, axis[0], constf(b, .5f)),
                            constf(b, 1.0f / (float)(preserve ? pw : lw)));
                    y = op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_ADD, axis[1], constf(b, .5f)),
                            constf(b, 1.0f / (float)(preserve ? ph : lh)));
                    uint16_t z =
                        op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_ADD, axis[2], constf(b, .5f)),
                            constf(b, 1.0f / (float)pd));
                    uint16_t tex =
                        add(b, I(.op = SGX535_FS_TEX, .dim = preserve ? 3 : 2, .src = {x, y, z}));
                    uint16_t c[4];
                    for (unsigned k = 0; k < 4; ++k)
                        c[k] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex}));
                    outputs(b, c[0], c[1], c[2], c[3]);
                    enum sgx535_fs_status st = sgx535_fs_compile(b->ir, b->n, &key, &body);
                    if (st != SGX535_FS_OK)
                        fprintf(stderr, "shape %u/%u/%u preserve %u compile %d at %u %s\n", xb, yb,
                                zb, preserve, st, body.failed_at, body.reason ? body.reason : "");
                    CHECK(st == SGX535_FS_OK);
                    if (st != SGX535_FS_OK)
                        continue;
                    st = sgx535_fs_link(&body, &ek, &variant);
                    CHECK(st == SGX535_FS_OK);
                    if (st != SGX535_FS_OK)
                        continue;
                    if (variant.instruction_count > max_words)
                        max_words = variant.instruction_count;
                    if (variant.temps > max_temps)
                        max_temps = variant.temps;
                    if (variant.constant_count > max_sa)
                        max_sa = variant.constant_count;
                }
    printf("fbo3d shape sweep: 1024 links; max instructions=%u temps=%u SA=%u\n", max_words,
           max_temps, max_sa);
    free(b);
}

/* A fragment over 1024 instructions, with a forward
 * branch spanning that many. Both outcomes must still match the IR. */
static void long_fragment_branch(void)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    static const struct sgx535_fs_epilogue_key opaque = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                         .colormask = 15};
    CHECK(b != NULL);
    if (!b)
        return;
    static const struct {
        uint32_t from, to, encoded;
        bool valid;
    } offsets[] = {{0, 2047, 0x7ff, true}, {2048, 0, 0x800, true},    {0, 2048, 0, false},
                   {2049, 0, 0, false},    {0, UINT32_MAX, 0, false}, {UINT32_MAX, 0, 0, false}};
    for (unsigned i = 0; i < sizeof(offsets) / sizeof(offsets[0]); i++) {
        uint32_t encoded = 0xdeadbeefu;
        CHECK(sgx535_fs_branch_displacement(offsets[i].from, offsets[i].to, &encoded) ==
              offsets[i].valid);
        CHECK(encoded == (offsets[i].valid ? offsets[i].encoded : 0xdeadbeefu));
    }
    CHECK(!sgx535_fs_branch_displacement(0, 0, NULL));
    uint16_t x = add(b, I(.op = SGX535_FS_INPUT));
    uint16_t condition = add(b, I(.op = SGX535_FS_UNIFORM));
    uint16_t step = constf(b, 1.0f / 4096.0f);
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {x}));
    add(b, I(.op = SGX535_FS_IF, .src = {condition}));
    for (unsigned i = 0; i < 1500; i++)
        x = op2(b, SGX535_FS_ADD, x, step);
    add(b, I(.op = SGX535_FS_STORE, .index = 0, .src = {x}));
    add(b, I(.op = SGX535_FS_ENDIF));
    x = add(b, I(.op = SGX535_FS_LOAD, .index = 0));
    outputs(b, x, x, x, x);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    CHECK(body.instruction_count > 1500 && body.instruction_count <= 2047);
    CHECK(sgx535_fs_link(&body, &opaque, &variant) == SGX535_FS_OK);
    bool long_branch = false;
    for (uint32_t i = 0; i < body.instruction_count; i++) {
        uint32_t w0 = body.words[2u * i], w1 = body.words[2u * i + 1u];
        if ((w1 >> 27) == 31u && (w1 & 64u) && (w0 & 0xfffu) > 1024u && (w0 & 0xfffu) <= 2047u)
            long_branch = true;
    }
    CHECK(long_branch);
    for (unsigned chosen = 0; chosen < 2; chosen++) {
        struct inputs in = {0};
        struct sgx535_sim sim;
        uint32_t reference[4];
        bool killed[4] = {false, false, false, false};
        in.height = 64.0f;
        in.uniform[0] = sgx535_sim_bits((float)chosen);
        for (unsigned p = 0; p < 4; p++)
            in.varying[p][0][0] = 0.125f;
        load(&sim, &key, &in);
        CHECK(sgx535_sim_run(&sim, variant.words, variant.instruction_count));
        CHECK(interpret(b->ir, b->n, &in, reference, killed));
        for (unsigned p = 0; p < 4; p++)
            CHECK(sim.pixel[p].o[0] == reference[p] && !killed[p]);
    }
    /* Exercise the last legal body slot and the extra linker storage. */
    b->n = 0;
    const uint16_t first = add(b, I(.op = SGX535_FS_INPUT));
    x = first;
    step = constf(b, 1.0f / 4096.0f);
    for (unsigned i = 0; i < 2044; i++)
        x = op2(b, SGX535_FS_ADD, x, step);
    /* the movc and the copies of its negated arms */
    x = add(b, I(.op = SGX535_FS_SEL, .mod = {0, SGX535_USE_NEG, SGX535_USE_NEG},
                 .src = {x, first, step}));
    add(b, I(.op = SGX535_FS_OUTPUT, .index = SGX535_FS_COLOR_R, .src = {x}));
    CHECK(b->n == SGX535_FS_MAX_INSTRUCTIONS);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    CHECK(body.instruction_count == SGX535_FS_MAX_WORDS / 2u);
    CHECK(sgx535_fs_link(&body, &opaque, &variant) == SGX535_FS_OK);
    CHECK(variant.instruction_count > body.instruction_count &&
          variant.instruction_count <= SGX535_FS_MAX_WORDS / 2u + SGX535_FS_MAX_EPILOGUE &&
          variant.instruction_count * 8u <= 32768u);
    free(b);
}

/* ---- COLOR0 as one integer instruction (fs_emit.c color_word) ------------------------------ */

static uint32_t rnd32(unsigned *s)
{
    const uint32_t hi = (uint32_t)rnd(s), mid = (uint32_t)rnd(s);
    return hi << 17 ^ mid << 2 ^ (uint32_t)rnd(s);
}
/* X op Y as the USSE makes it, from any operands; a denormal result may be a zero (FLUSH). */
static float limit_result(uint8_t op, float x, float y, bool flush)
{
    const uint32_t a = sgx535_sim_bits(x), b = sgx535_sim_bits(y);
    float r = op == SGX535_LIMIT_MUL ? x * y : x + y;
    if (sgx535_f32_plain(a) && sgx535_f32_plain(b)) {
        const uint32_t own =
            op == SGX535_LIMIT_MUL ? sgx535_f32_product(a, b) : sgx535_f32_sum(a, b);
        r = sgx535_f32_plain(own) || isinf(sgx535_sim_f32(own)) ? sgx535_sim_f32(own) : r;
    }
    return flush && fabsf(r) < FLT_MIN ? copysignf(0.0f, r) : r;
}
/* Limits computed from uniforms: random expressions whose USSE result, with whatever is open about
 * it rolled, lies in the range that the draw counts with. A range without a NaN has none. */
static void loop_limits(unsigned *seed)
{
    static const float special[] = {0.0f,    -0.0f,  1.0f,    -1.0f,         0.5f,      2.0f,
                                    3.0f,    1e-40f, NAN,     INFINITY,      -INFINITY, 1e30f,
                                    -1e-30f, 0.1f,   FLT_MIN, 1.5f * FLT_MIN};
    unsigned bounded = 0, points = 0;
    for (unsigned n = 0; n < 200000u; n++) {
        struct sgx535_loop_value v[12];
        struct sgx535_loop_range r[12];
        float is[12];
        uint32_t cb[4];
        const uint32_t count = 1u + rnd32(seed) % 12u;
        for (unsigned k = 0; k < 4; k++) {
            const float u =
                rnd32(seed) % 4u
                    ? (float)(int32_t)(rnd32(seed) % 400u - 200u) / (rnd32(seed) % 2u ? 8.0f : 1.0f)
                    : special[rnd32(seed) % (sizeof(special) / sizeof(special[0]))];
            cb[k] = sgx535_sim_bits(u);
        }
        for (uint32_t k = 0; k < count; k++) {
            const uint32_t of = k ? k : 1u;
            v[k] = (struct sgx535_loop_value){
                .op = k ? (uint8_t)(rnd32(seed) % (SGX535_LIMIT_RCP + 1u)) : SGX535_LIMIT_FLOAT,
                .a = (uint8_t)(rnd32(seed) % of),
                .b = (uint8_t)(rnd32(seed) % of),
                .c = (uint8_t)(rnd32(seed) % of),
                .word = rnd32(seed) % 5u};
            if (v[k].op == SGX535_LIMIT_CONSTANT)
                v[k].word = sgx535_sim_bits((float)(int32_t)(rnd32(seed) % 64u - 32u) * 0.375f);
            r[k] = sgx535_loop_any();
            r[k] = sgx535_loop_value(&v[k], r[v[k].a], r[v[k].b], r[v[k].c], cb, 4);
            const float a = k ? is[v[k].a] : 0.0f, b = k ? is[v[k].b] : 0.0f,
                        c = k ? is[v[k].c] : 0.0f;
            const bool flush = rnd32(seed) & 1u;
            float x = special[rnd32(seed) % (sizeof(special) / sizeof(special[0]))];
            switch (v[k].op) {
            case SGX535_LIMIT_CONSTANT:
                x = sgx535_sim_f32(v[k].word);
                break;
            case SGX535_LIMIT_FLOAT:
            case SGX535_LIMIT_INTEGER:
                if (v[k].word < 4u)
                    x = v[k].op == SGX535_LIMIT_FLOAT ? sgx535_sim_f32(cb[v[k].word])
                                                      : (float)(int32_t)cb[v[k].word];
                break;
            case SGX535_LIMIT_LESS:
                x = a < b && !(flush && b - a < FLT_MIN);
                break;
            case SGX535_LIMIT_NOT_LESS:
                x = a >= b || (flush && b - a < FLT_MIN);
                break;
            case SGX535_LIMIT_SELECT:
                x = a != 0.0f && !(flush && fabsf(a) < FLT_MIN) ? b : c;
                break;
            case SGX535_LIMIT_ADD:
            case SGX535_LIMIT_MUL:
                x = limit_result(v[k].op, a, b, flush);
                break;
            case SGX535_LIMIT_MIN:
                x = fminf(a, b);
                break;
            case SGX535_LIMIT_MAX:
                x = fmaxf(a, b);
                break;
            case SGX535_LIMIT_NEG:
                x = -a;
                break;
            case SGX535_LIMIT_ABS:
                x = fabsf(a);
                break;
            case SGX535_LIMIT_FRACT: {
                const double part = (double)a - floor(a);
                x = (float)part;
                if (x != part) /* rounded either way */
                    x = nextafterf(x, flush ? 0.0f : 1.0f);
                break;
            }
            case SGX535_LIMIT_RCP:
                x = 1.0f / a * (1.0f + ((float)(rnd32(seed) % 9u) - 4.0f) * 0x1p-20f);
                break;
            }
            is[k] = x;
            CHECK(!(r[k].lo > r[k].hi) && (r[k].lo == r[k].lo) == (r[k].hi == r[k].hi));
            CHECK(r[k].lo != r[k].lo || (x >= r[k].lo && x <= r[k].hi));
            bounded += r[k].lo > -INFINITY || r[k].hi < INFINITY;
            points += r[k].lo == r[k].hi;
        }
    }
    printf("limits of loops: %u ranges with an end, %u of one number\n", bounded, points);
    CHECK(bounded > 100000u && points > 100000u);
}

static unsigned umax(unsigned a, unsigned b)
{
    return a > b ? a : b;
}
/* The B8G8R8A8 byte of GL channel K (R, G, B, A in bytes 2, 1, 0, 3). */
static unsigned lane_of(unsigned k)
{
    return k == 3 ? 3u : 2u - k;
}
static unsigned byte_at(uint32_t w, unsigned k)
{
    return w >> 8u * lane_of(k) & 0xffu;
}
/* A dword whose GL channel K is B[K]. */
static uint32_t channels(const unsigned b[4])
{
    uint32_t w = 0;
    for (unsigned k = 0; k < 4; k++)
        w |= (uint32_t)(b[k] & 0xffu) << 8u * lane_of(k);
    return w;
}
/* Distinct bytes per channel: channel K of V's word is V + STEP x K. */
static uint32_t spread(unsigned v, unsigned step)
{
    const unsigned b[4] = {v, v + step, v + 2u * step, v + 3u * step};
    return channels(b);
}

/* Texture environments on unit 0 with the colour in varying 0 and the coordinates in varying 1,
 * as Mesa's fixed-function program and the equivalent GLSL give them. REFERENCE multiplies each
 * output by 1.0, which keeps the F32 program with the same values. */
enum {
    ENV_REPLACE,
    ENV_MODULATE,
    ENV_ADD,
    ENV_REPLACE_RGB,
    ENV_MODULATE_RGB,
    ENV_SQUARE_ALPHA,
    ENV_COLOR_HALF,
    ENV_COLOUR,   /* no texture */
    ENV_COMBINE2, /* GL_COMBINE MODULATE, RGB_SCALE 2 */
    ENV_COMBINE4, /* RGB_SCALE 4, ALPHA_SCALE 2 */
    ENV_LIGHTMAP, /* a second texel (unit 1, coordinates in varying 2) x the first x 2 */
    ENV_THREE,    /* the texel x the colour x a second texel */
    ENV_ASCALE2,  /* RGB_SCALE 1, ALPHA_SCALE 2 */
    ENV_ASCALE4,  /* RGB_SCALE 1, ALPHA_SCALE 4 */
    ENV_SQUARE2,  /* the texel's alpha squared x 2 beside the colour */
    ENV_VMODEL,   /* Quake's view model: (the texel x the colour x 2) + a second texel, the
                   * alpha the three's product (Mesa's MODULATE scaled, then ADD) */
    /* RGB textures (B8G8R8X8, the alpha swizzle 1), as Quake loads its skins: */
    ENV_COMBINE2_RGB, /* ENV_COMBINE2's program: the texel's alpha is 1 (Quake's alias models) */
    ENV_VMODEL_RGB,   /* the view model: unit 1's GL_ADD keeps the alpha before it (Mesa's
                       * calculate_derived_texenv), so the alpha is the skin's 1 x the colour's */
    ENV_TEXEL2,       /* the texel alone x 2, the alpha the texel's (no fixed-function form) */
    /* scales of 8 (no fixed-function form): */
    ENV_COMBINE8, /* the texel x the colour x 8 (8.0; the alpha's 2.0 and 4.0) */
    ENV_WIDE,     /* QuakeSpasm's world with wide lightmaps and overbright (NIR folds its x 4
                   * and x 2 into 8.0): the texel x unit 1's x 8, the alpha the colour alone */
    ENV_WIDE_ADD, /* ENV_WIDE plus the colour in R, G and B (its fullbright texture's sum) */
    /* QuakeSpasm's fullbright world (ENV_WIDE_ADD, x 8, and x 2 without wide lightmaps), the
     * alpha its Alpha uniform (UNIFORM_BASE + 3), a fourth source beside the colour: */
    ENV_FULLBRIGHT8,
    ENV_FULLBRIGHT2,
    ENV_SUM_ALONE, /* the texel + unit 1's in R, G and B, the alpha the colour alone */
};
#define UNIFORM_BASE 4u /* the uniform colour's first constant-buffer dword */
/* GL's fog after the colour (TEXENV_FOG >= 0: texenv_program applies it), as st's fog lowering
 * (st_nir_lower_fog) reaches our IR: the fog coordinate in varying 3, the parameters in dwords
 * 8-11, the fog colour in 12-15; f = clamp(FOGC p.x + p.y) (LINEAR, MUL then ADD), min(exp2(-FOGC
 * p.z), 1) (EXP), min(exp2(-(FOGC p.w)^2), 1) (EXP2); RGB = C f + F (1 - f), the alpha C's. */
enum { FOG_LINEAR, FOG_EXP, FOG_EXP2, FOG_SHARED };
#define FOG_PARAMS 8u
#define FOG_COLOUR 12u
static int texenv_fog = -1;
/* the blend as one MAD, C f + (F (1 - f)): st's nir_ffma_weak where the product fuses */
static bool texenv_fog_mad;
/* the clamp after the last stage: Mesa's (MAX 0 inside MIN 1), none (a colour sum's, an ARB
 * program's or GLSL's colour before fog), one bound alone, or MIN 1 inside MAX 0 */
enum { LAST_CLAMP, LAST_NONE, LAST_MAX, LAST_MIN, LAST_MIN_MAX };
static unsigned texenv_last;
/* the blend as GLSL's mix() reaches our IR (nir_lower_flrp, then the fusion of a product that is
 * only added): mix(F, C, f), mix(C, F, f) and each with 1 - f in f's place; 0 is the sum above */
enum { BLEND_SUM, BLEND_MIX, BLEND_MIX_SWAPPED, BLEND_MIX_REST, BLEND_MIX_SWAPPED_REST, BLENDS };
static unsigned texenv_fog_blend;
/* whether f weighs the fog colour instead of C */
static bool fog_weighs_fog(unsigned blend)
{
    return blend == BLEND_MIX_SWAPPED || blend == BLEND_MIX_REST;
}
/* X + W (Y - X), X the fog colour's channel U and Y C, or X C and Y U (SWAPPED) */
static uint16_t fog_mix(struct builder *b, uint16_t c, uint16_t u, uint16_t w, bool swapped)
{
    const struct sgx535_fs_instruction p = b->ir[c];
    const bool product = p.op == SGX535_FS_MUL && !p.mod[0] && !p.mod[1];
    if (!swapped)
        return add(b,
                   I(.op = SGX535_FS_MAD,
                     .src = {w,
                             product ? add(b, I(.op = SGX535_FS_MAD, .src = {p.src[0], p.src[1], u},
                                                .mod = {0, 0, SGX535_USE_NEG}))
                                     : add(b, I(.op = SGX535_FS_ADD, .src = {c, u},
                                                .mod = {0, SGX535_USE_NEG})),
                             u}));
    if (!product)
        return add(
            b,
            I(.op = SGX535_FS_MAD,
              .src = {w, add(b, I(.op = SGX535_FS_ADD, .src = {u, c}, .mod = {0, SGX535_USE_NEG})),
                      c}));
    const uint16_t difference =
        add(b, I(.op = SGX535_FS_MAD, .src = {p.src[0], p.src[1], u}, .mod = {SGX535_USE_NEG}));
    return add(b, I(.op = SGX535_FS_MAD,
                    .src = {p.src[0], p.src[1], op2(b, SGX535_FS_MUL, w, difference)}));
}
static void fog_after(struct builder *b, uint16_t out[4], unsigned mode)
{
    const uint16_t fogc = add(b, I(.op = SGX535_FS_INPUT, .index = 3)), zero = constf(b, 0.0f),
                   one = constf(b, 1.0f);
    const uint16_t p = add(
        b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(FOG_PARAMS + (mode == FOG_SHARED   ? 1u
                                                                        : mode == FOG_LINEAR ? 0u
                                                                        : mode == FOG_EXP ? 2u
                                                                                          : 3u))));
    uint16_t f = op2(b, SGX535_FS_MUL, fogc, p);
    if (mode == FOG_SHARED) /* sat(m + m FOGC), m = FOGC p.y read twice: no FMAD of it */
        f = op2(b, SGX535_FS_MAX, op2(b, SGX535_FS_ADD, f, op2(b, SGX535_FS_MUL, f, fogc)), zero);
    else if (mode == FOG_LINEAR)
        f = op2(b, SGX535_FS_MAX,
                op2(b, SGX535_FS_ADD, f,
                    add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(FOG_PARAMS + 1u)))),
                zero);
    else {
        if (mode == FOG_EXP2)
            f = op2(b, SGX535_FS_MUL, f, f);
        f = add(b, I(.op = SGX535_FS_EXP2, .src = {f}, .mod = {SGX535_USE_NEG}));
    }
    f = op2(b, SGX535_FS_MIN, f, one);
    const uint16_t rest =
        add(b, I(.op = SGX535_FS_ADD, .src = {one, f}, .mod = {0, SGX535_USE_NEG}));
    for (unsigned k = 0; k < 3; k++) {
        if (texenv_fog_blend) {
            const uint16_t u =
                add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(FOG_COLOUR + k)));
            const bool minus = texenv_fog_blend >= BLEND_MIX_REST;
            out[k] = fog_mix(b, out[k], u, minus ? rest : f,
                             texenv_fog_blend == BLEND_MIX_SWAPPED ||
                                 texenv_fog_blend == BLEND_MIX_SWAPPED_REST);
            continue;
        }
        const uint16_t share =
            op2(b, SGX535_FS_MUL,
                add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(FOG_COLOUR + k))), rest);
        out[k] = texenv_fog_mad ? add(b, I(.op = SGX535_FS_MAD, .src = {out[k], f, share}))
                                : op2(b, SGX535_FS_ADD, op2(b, SGX535_FS_MUL, out[k], f), share);
    }
}
static uint32_t texenv_program(struct builder *b, unsigned env, bool colour_first, bool saturate,
                               bool reference, bool uniform)
{
    uint16_t c[4], t[4], out[4];
    const uint16_t tex =
        add(b, I(.op = SGX535_FS_TEX, .dim = 2,
                 .src = {add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0)),
                         add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1))}));
    const uint16_t zero = constf(b, 0.0f), one = constf(b, 1.0f), half = constf(b, 0.5f);
    if (env == ENV_COMBINE2_RGB)
        env = ENV_COMBINE2;
    const bool combine = env >= ENV_COMBINE2;
    uint16_t two = 0, four = 0, eight = 0, tex1 = 0, t1[4] = {0};
    if (combine) /* Mesa's combine clamps after the scale */
        saturate = true, two = constf(b, 2.0f), four = constf(b, 4.0f);
    if (env >= ENV_COMBINE8)
        eight = constf(b, 8.0f);
    if (env == ENV_LIGHTMAP || env == ENV_THREE || env == ENV_VMODEL || env == ENV_VMODEL_RGB ||
        env >= ENV_WIDE)
        tex1 = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .index = 1,
                        .src = {add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = 0)),
                                add(b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = 1))}));
    for (unsigned k = 0; tex1 && k < 4; k++)
        t1[k] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex1}));
    for (unsigned k = 0; k < 4; k++) {
        c[k] = uniform ? add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(UNIFORM_BASE + k)))
                       : add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = (uint8_t)k));
        t[k] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex}));
    }
    for (unsigned k = 0; k < 4; k++) {
        const bool rgb = k < 3;
        const uint16_t x = colour_first ? c[k] : t[k], y = colour_first ? t[k] : c[k];
        switch (env) {
        case ENV_REPLACE:
            out[k] = t[k];
            break;
        case ENV_REPLACE_RGB: /* GL_RGB: the alpha is the fragment's */
            out[k] = rgb ? t[k] : c[k];
            break;
        case ENV_MODULATE_RGB:
            out[k] = rgb ? op2(b, SGX535_FS_MUL, x, y) : c[k];
            break;
        case ENV_ADD: /* GL_ADD: RGB summed, alpha multiplied */
            out[k] = op2(b, rgb ? SGX535_FS_ADD : SGX535_FS_MUL, x, y);
            break;
        case ENV_SQUARE_ALPHA: /* a source squared beside the other */
            out[k] = rgb ? op2(b, SGX535_FS_MUL, x, y) : op2(b, SGX535_FS_MUL, t[k], t[k]);
            break;
        case ENV_COLOUR:
            out[k] = c[k];
            break;
        case ENV_COLOR_HALF: /* arithmetic outside the byte forms */
            out[k] = op2(b, SGX535_FS_MUL, c[k], half);
            break;
        case ENV_TEXEL2:
            out[k] = rgb ? op2(b, SGX535_FS_MUL, t[k], two) : t[k];
            break;
        case ENV_COMBINE2: /* Mesa scales the first factor */
            out[k] = op2(b, SGX535_FS_MUL, rgb ? op2(b, SGX535_FS_MUL, x, two) : x, y);
            break;
        case ENV_COMBINE4:
            out[k] = op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_MUL, x, rgb ? four : two), y);
            break;
        case ENV_LIGHTMAP: /* unit 0 a GL_RGB texel, so the alpha is the colour's (Quake's world) */
            out[k] = rgb ? op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_MUL, t[k], two), t1[k])
                         : op2(b, SGX535_FS_MUL, t1[k], c[k]);
            break;
        case ENV_THREE:
            out[k] = op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_MUL, x, y), t1[k]);
            break;
        case ENV_COMBINE8:
            out[k] = rgb ? op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_MUL, x, eight), y)
                         : op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_MUL, x, two),
                               op2(b, SGX535_FS_MUL, y, four));
            break;
        case ENV_WIDE:
        case ENV_WIDE_ADD: {
            const uint16_t lit = op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_MUL, eight, t[k]), t1[k]);
            out[k] = !rgb ? c[k] : env == ENV_WIDE ? lit : op2(b, SGX535_FS_ADD, lit, c[k]);
            break;
        }
        case ENV_SUM_ALONE:
            out[k] = rgb ? op2(b, SGX535_FS_ADD, t[k], t1[k]) : c[k];
            break;
        case ENV_FULLBRIGHT8:
        case ENV_FULLBRIGHT2:
            out[k] =
                !rgb ? add(b, I(.op = SGX535_FS_UNIFORM, .index = UNIFORM_BASE + 3u))
                     : op2(b, SGX535_FS_ADD,
                           op2(b, SGX535_FS_MUL,
                               op2(b, SGX535_FS_MUL, env == ENV_FULLBRIGHT8 ? eight : two, t[k]),
                               t1[k]),
                           c[k]);
            break;
        case ENV_ASCALE2:
        case ENV_ASCALE4:
            out[k] = rgb ? op2(b, SGX535_FS_MUL, x, y)
                         : op2(b, SGX535_FS_MUL,
                               op2(b, SGX535_FS_MUL, x, env == ENV_ASCALE2 ? two : four), y);
            break;
        case ENV_SQUARE2:
            out[k] = rgb ? op2(b, SGX535_FS_MUL, x, y)
                         : op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_MUL, t[k], two), t[k]);
            break;
        case ENV_VMODEL:
        case ENV_VMODEL_RGB: { /* unit 0 clamps after its scale; unit 1's alpha MODULATE does not */
            const uint16_t product = op2(b, SGX535_FS_MUL, x, y);
            if (env == ENV_VMODEL_RGB && !rgb) { /* unit 0's alpha, clamped below */
                out[k] = product;
                break;
            }
            const uint16_t unit0 = op2(
                b, SGX535_FS_MIN,
                op2(b, SGX535_FS_MAX, rgb ? op2(b, SGX535_FS_MUL, product, two) : product, zero),
                one);
            out[k] = op2(b, rgb ? SGX535_FS_ADD : SGX535_FS_MUL, unit0, t1[k]);
            break;
        }
        default:
            out[k] = op2(b, SGX535_FS_MUL, x, y);
        }
        if ((saturate || env == ENV_ADD) && !(env == ENV_VMODEL && k == 3)) {
            if (texenv_last == LAST_MIN_MAX)
                out[k] = op2(b, SGX535_FS_MIN, out[k], one);
            if (texenv_last != LAST_NONE && texenv_last != LAST_MIN)
                out[k] = op2(b, SGX535_FS_MAX, out[k], zero);
            if (texenv_last == LAST_CLAMP || texenv_last == LAST_MIN)
                out[k] = op2(b, SGX535_FS_MIN, out[k], one);
        }
        if (reference)
            out[k] = op2(b, SGX535_FS_MUL, out[k], one);
    }
    if (texenv_fog >= 0)
        fog_after(b, out, (unsigned)texenv_fog);
    outputs(b, out[0], out[1], out[2], out[3]);
    return b->n;
}
/* the colour: an F32 varying (unclamped or clamped), a packed one, a vec4 uniform in [0, 1]
 * (Mesa's current-attribute colour: a glColor before glBegin, no colour array), or a packed flat
 * one, whose bytes count as exact */
enum { COLOUR_F32, COLOUR_UNORM, COLOUR_PACKED, COLOUR_UNIFORM, COLOUR_FLAT };
static struct sgx535_fs_key texenv_key(unsigned colour)
{
    struct sgx535_fs_key k;
    memset(&k, 0, sizeof(k));
    if (colour != COLOUR_UNIFORM)
        k.varying[0] =
            (struct sgx535_fs_varying){colour == COLOUR_FLAT ? SGX535_FS_FLAT : SGX535_FS_SMOOTH, 4,
                                       colour == COLOUR_PACKED || colour == COLOUR_FLAT ? 10 : 0};
    k.varying[1] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
    k.varying[2] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
    k.unorm = (uint16_t)(colour == COLOUR_UNORM);
    k.unorm_uniform = (uint16_t)(colour == COLOUR_UNIFORM ? UNIFORM_BASE + 1u : 0u);
    k.unorm_channels = (uint8_t)(colour == COLOUR_UNIFORM ? 15u : 0u);
    return k;
}
static enum sgx535_fs_status texenv_link(const struct sgx535_fs_instruction *ir, uint32_t n,
                                         const struct sgx535_fs_key *key,
                                         const struct sgx535_fs_epilogue_key *epilogue,
                                         struct sgx535_fs_variant *out)
{
    static const struct sgx535_fs_epilogue_key opaque = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                         .colormask = 15};
    const enum sgx535_fs_status status = sgx535_fs_compile(ir, n, key, &body);
    CHECK(unorm_refuses_nothing("texenv", ir, n, key, epilogue ? epilogue : &opaque));
    return status != SGX535_FS_OK ? status
                                  : sgx535_fs_link(&body, epilogue ? epilogue : &opaque, out);
}
/* The quad's inputs: the colour C (B8G8R8A8, as F32 for an F32 colour), the texel T (T1 unit 1's), the target's
 * bytes O0 before the draw, the blend colour, the faces and the ISP state the visibility test
 * feeds back (NULL: everything passes); U, the uniform colour's F32 values (its bytes packed as
 * the draw packs SGX535_FS_CONSTANT_UNIFORM_U8X4, or U8X1 its dword's byte four times). */
struct texenv_quad {
    uint32_t c[4], t[4], t1[4], o0[4], blend_color;
    unsigned back[4];
    const struct sgx535_fs_feedback *feedback;
    float u[4];
    /* GL's fog (color_word_fog): the fog coordinate per pixel (a one-dword F32 varying) and the
     * F32 constant buffer the uniforms read (NULL: U by the dword's channel) */
    const float *fogc, *cb;
    /* an F32 COL0 off the byte grid: pixel P's channel K at CF[4 P + K] (NULL: C's bytes / 255) */
    const float *cf;
    struct container_reads *container; /* color_word_container */
};
/* Reads of containers of 96 x 80 texels in 128 x 128: every unit's coordinates in, and what the
 * texture unit was asked and answered. */
struct container_reads {
    float at[4][2]; /* per pixel */
    struct {
        uint32_t sampler, plane, lodm, texel;
        uint32_t coord[2], lod, grad[4]; /* F32 bits */
    } read[8];
    unsigned count;
    const struct sgx535_sim *sim;
};
/* Texel X, Y of unit S holds X + 96 Y + 31 S (mod 256) in its first byte, distinct others. */
static uint32_t container_texel(void *data, unsigned sampler, unsigned plane, const float c[3],
                                unsigned dim)
{
    struct container_reads *r = data;
    const uint32_t x = (uint32_t)(int32_t)floorf(c[0] * 128.0f) & 127u,
                   y = (uint32_t)(int32_t)floorf(c[1] * 128.0f) & 127u,
                   texel = spread(x + 96u * y + 31u * sampler, 67);
    CHECK(dim == 2 && r->count < 8);
    if (r->count >= 8)
        return 0;
    const unsigned i = r->count++;
    r->read[i].sampler = sampler, r->read[i].plane = plane, r->read[i].texel = texel;
    r->read[i].lodm = r->sim->smp_lodm;
    r->read[i].lod = r->sim->smp_lodm ? sgx535_sim_bits(r->sim->smp_lod) : 0;
    for (unsigned k = 0; k < 2; k++)
        r->read[i].coord[k] = sgx535_sim_bits(c[k]);
    for (unsigned k = 0; r->sim->smp_lodm == 3 && k < 4; k++)
        r->read[i].grad[k] = sgx535_sim_bits(r->sim->smp_grad[k]);
    return texel;
}
static uint32_t container_constant(const struct sgx535_fs_constant *k)
{
    static const float n[2] = {96.0f, 80.0f}, lod[4] = {0.0f, -1000.0f, 1000.0f, 15.0f};
    const unsigned axis = k->value >> 1 & 1u;
    return k->kind == SGX535_FS_CONSTANT_TEXTURE   ? 0x7e000000u | (k->value >> 2) << 2
           : k->kind == SGX535_FS_CONSTANT_TEXSIZE ? sgx535_sim_bits(n[k->value & 1u])
           : k->kind == SGX535_FS_CONSTANT_LOD
               ? sgx535_sim_bits(lod[k->value & 3u])
               : sgx535_sim_bits(k->value & 1u ? 0.0f : n[axis] / 128.0f); /* the map */
}
static uint32_t unit_byte(float x)
{
    return (uint32_t)lrintf((x != x ? 0.0f : x < 0.0f ? 0.0f : x > 1.0f ? 1.0f : x) * 255.0f);
}
static bool texenv_run(const struct sgx535_fs_variant *v, const struct texenv_quad *q,
                       uint32_t o0[4], bool discarded[4])
{
    static const struct sgx535_fs_feedback pass = {
        .depth_func = 7, .stencil_func = 7, .back_func = 7, .alpha_func = 7};
    uint32_t feedback[2], work[SGX535_FS_MAX_INPUTS + SGX535_FS_MAX_STEPS] = {0};
    struct sgx535_sim sim;
    memset(&sim, 0, sizeof(sim));
    sgx535_fs_feedback_words(q->feedback ? q->feedback : &pass, feedback);
    for (unsigned k = 0; q->cb && k < body.work.inputs; k++) /* V is BODY's */
        work[k] = body.work.input[k].kind == SGX535_FS_CONSTANT_UNIFORM
                      ? sgx535_sim_bits(q->cb[body.work.input[k].value])
                      : body.work.input[k].value;
    for (uint32_t k = 0; k < v->constant_count; k++)
        if (v->constant[k].kind == SGX535_FS_CONSTANT_LITERAL)
            sim.sa[k] = v->constant[k].value;
        else if (v->constant[k].kind == SGX535_FS_CONSTANT_COMPUTED) {
            CHECK(q->cb && sgx535_fs_compute(&body.work, work));
            sim.sa[k] = work[SGX535_FS_MAX_INPUTS + v->constant[k].value];
        } else if (v->constant[k].kind == SGX535_FS_CONSTANT_UNIFORM)
            sim.sa[k] = sgx535_sim_bits(q->cb ? q->cb[v->constant[k].value]
                                              : q->u[(v->constant[k].value - UNIFORM_BASE) & 3u]);
        else if (v->constant[k].kind == SGX535_FS_CONSTANT_UNIFORM_U8X4) {
            const unsigned b[4] = {unit_byte(q->u[0]), unit_byte(q->u[1]), unit_byte(q->u[2]),
                                   unit_byte(q->u[3])};
            CHECK(v->constant[k].value == UNIFORM_BASE);
            sim.sa[k] = channels(b);
        } else if (v->constant[k].kind == SGX535_FS_CONSTANT_UNIFORM_U8X1)
            sim.sa[k] = unit_byte(q->u[(v->constant[k].value - UNIFORM_BASE) & 3u]) * 0x01010101u;
        else if (v->constant[k].kind == SGX535_FS_CONSTANT_EPILOGUE)
            sim.sa[k] = v->constant[k].value == SGX535_FS_BLEND_COLOR
                            ? q->blend_color
                            : feedback[(v->constant[k].value - 1u) & 1u]; /* both faces alike */
        else if (q->container)
            sim.sa[k] = container_constant(&v->constant[k]);
    if (q->container) {
        q->container->sim = &sim, q->container->count = 0;
        sim.sample = container_texel, sim.sample_data = q->container;
    }
    for (unsigned p = 0; p < 4; p++) {
        sim.pixel[p].o[0] = q->o0[p];
        sim.pixel[p].g16 = q->back[p];
        for (uint32_t i = 0; i < v->iteration_count; i++) {
            const struct sgx535_fs_iteration *it = &v->iteration[i];
            const unsigned issue = it->douti >> 12 & 15u;
            if (it->texture)
                sim.pixel[p].pa[it->pa] = it->sampler ? q->t1[p] : q->t[p];
            else if (q->container && it->dwords == 2) /* every unit's coordinates */
                for (unsigned k = 0; k < 2; k++)
                    sim.pixel[p].pa[it->pa + k] = sgx535_sim_bits(q->container->at[p][k]);
            else if (issue == 10)
                sim.pixel[p].pa[it->pa] = q->c[p];
            else if (q->fogc && it->dwords == 1) /* the fog coordinate's slot */
                sim.pixel[p].pa[it->pa] = sgx535_sim_bits(q->fogc[p]);
            else if (issue == 0)
                for (unsigned k = 0; k < 4; k++)
                    sim.pixel[p].pa[it->pa + k] = sgx535_sim_bits(
                        q->cf ? q->cf[4u * p + k] : (float)byte_at(q->c[p], k) / 255.0f);
        }
    }
    if (!sgx535_sim_run(&sim, v->words, v->phase2 ? v->phase2 : v->instruction_count) ||
        (v->phase2 &&
         !sgx535_sim_run(&sim, v->words + 2u * v->phase2, v->instruction_count - v->phase2)))
        return false;
    for (unsigned p = 0; p < 4; p++) {
        o0[p] = sim.pixel[p].o[0];
        if (discarded)
            discarded[p] = sim.pixel[p].discarded;
    }
    return true;
}
/* GL's channel K for the environment on UNORM8 colour C and texel T bytes. */
static unsigned texenv_exact(unsigned env, unsigned k, unsigned c, unsigned t)
{
    const unsigned product = (c * t + 127u) / 255u; /* round(c t / 255): never a tie */
    switch (env) {
    case ENV_REPLACE:
        return t;
    case ENV_REPLACE_RGB:
        return k < 3 ? t : c;
    case ENV_MODULATE_RGB:
        return k < 3 ? product : c;
    case ENV_ADD:
        return k < 3 ? (c + t > 255u ? 255u : c + t) : product;
    case ENV_SQUARE_ALPHA:
        return k < 3 ? product : (t * t + 127u) / 255u;
    default:
        return product;
    }
}
static void print_variant(const char *name, const struct sgx535_fs_variant *v)
{
    printf("%s: %u instructions, primary %u, phase2 %u\n", name, v->instruction_count, v->primary,
           v->phase2);
    for (uint32_t i = 0; i < v->iteration_count; i++)
        printf("  douti %08x pa%u x%u%s\n", v->iteration[i].douti, v->iteration[i].pa,
               v->iteration[i].dwords, v->iteration[i].texture ? " (texture)" : "");
    for (uint32_t i = 0; i < v->instruction_count; i++) {
        char text[160];
        if (!sgx535_sim_text(v->words[2 * i], v->words[2 * i + 1], text, sizeof(text)))
            snprintf(text, sizeof(text), "?");
        printf("  %08x %08x %s\n", v->words[2 * i], v->words[2 * i + 1], text);
    }
}

/* Every SOP2 and MOV color_word emits, over every colour byte with every texel byte in each
 * channel, the channels' bytes distinct: a product (s2, s2a against zero, src1 a PA or the
 * temporary an F32 colour is packed into), the clamped sum (zero.comp twice), a source alone
 * (zero.comp against zero, either side), mixed colour and alpha selectors and a source squared;
 * o0 against GL's rounded value and against the F32 program's. The model's SOP2 rounds once; the
 * Dell's and the LOOX's SOP2 runs showed no step off it on random bytes. */
static void color_word_rounding(void)
{
    static const struct {
        unsigned env;
        bool colour_first, saturate;
        const char *name;
    } envs[] = {
        {ENV_REPLACE, false, false, "replace"},
        {ENV_MODULATE, false, false, "modulate"},
        {ENV_MODULATE, true, true, "modulate-sat"},
        {ENV_ADD, true, false, "add"},
        {ENV_ADD, false, false, "add, texel first"},
        {ENV_REPLACE_RGB, false, false, "replace-rgb"},
        {ENV_MODULATE_RGB, true, false, "modulate-rgb"},
        {ENV_SQUARE_ALPHA, false, false, "square-alpha"},
        {ENV_SQUARE_ALPHA, true, false, "square-alpha, colour first"},
    };
    static const unsigned colours[] = {COLOUR_PACKED, COLOUR_UNORM, COLOUR_UNIFORM};
    static const unsigned steps[4][2] = {{85, 51}, {37, 101}, {255, 1}, {1, 255}};
    for (unsigned e = 0; e < sizeof(envs) / sizeof(envs[0]); e++)
        for (unsigned m = 0; m < 3; m++) {
            static struct sgx535_fs_variant word, f32;
            struct builder b = {.n = 0}, r = {.n = 0};
            const uint32_t n = texenv_program(&b, envs[e].env, envs[e].colour_first,
                                              envs[e].saturate, false,
                                              colours[m] == COLOUR_UNIFORM),
                           nr =
                               texenv_program(&r, envs[e].env, envs[e].colour_first,
                                              envs[e].saturate, true, colours[m] == COLOUR_UNIFORM);
            const struct sgx535_fs_key key = texenv_key(colours[m]);
            const bool lone = envs[e].env == ENV_REPLACE;
            unsigned exact_max = 0, f32_max = 0;
            CHECK(texenv_link(b.ir, n, &key, NULL, &word) == SGX535_FS_OK);
            const bool bytes = lone || colours[m] != COLOUR_UNORM;
            CHECK(body.color_form == (bytes ? SGX535_FS_COLOR_WORD : SGX535_FS_COLOR_PACKED_WORD));
            /* REPLACE moves the texel; one SOP2 otherwise (a uniform's bytes in an SA word); an
             * F32 colour adds its two packs */
            CHECK(word.instruction_count == (bytes ? 1u : 3u));
            CHECK(texenv_link(r.ir, nr, &key, NULL, &f32) == SGX535_FS_OK &&
                  body.color_form == SGX535_FS_COLOR_FLOAT);
            if (dump)
                print_variant(envs[e].name, &word);
            for (unsigned c = 0; c < 256; c++)
                for (unsigned t = 0; t < 256; t += 4)
                    for (unsigned s = 0; s < 4; s++) {
                        struct texenv_quad q = {.blend_color = 0};
                        uint32_t got[4], ref[4];
                        for (unsigned p = 0; p < 4; p++)
                            q.c[p] = spread(c, steps[s][0]), q.t[p] = spread(t + p, steps[s][1]);
                        for (unsigned k = 0; k < 4; k++)
                            q.u[k] = (float)byte_at(q.c[0], k) / 255.0f;
                        if (!texenv_run(&word, &q, got, NULL) || !texenv_run(&f32, &q, ref, NULL)) {
                            CHECK(false);
                            return;
                        }
                        for (unsigned p = 0; p < 4; p++)
                            for (unsigned k = 0; k < 4; k++) {
                                const unsigned x = byte_at(got[p], k),
                                               want =
                                                   texenv_exact(envs[e].env, k, byte_at(q.c[p], k),
                                                                byte_at(q.t[p], k));
                                exact_max = umax(exact_max, (unsigned)abs((int)x - (int)want));
                                f32_max =
                                    umax(f32_max, (unsigned)abs((int)x - (int)byte_at(ref[p], k)));
                            }
                    }
            CHECK(exact_max == 0 && f32_max == 0);
            if (dump)
                printf("%s (%s colour): every channel's 256x256 bytes, max error vs GL %u, vs "
                       "the F32 program %u\n",
                       envs[e].name,
                       colours[m] == COLOUR_PACKED    ? "packed"
                       : colours[m] == COLOUR_UNIFORM ? "uniform"
                                                      : "F32",
                       exact_max, f32_max);
        }
}

/* GL's channel K of a combine environment on the bytes of the colour C, the texel T and unit 1's
 * texel T1: the product, scaled, then clamped (2.5.2 of the GL 1.3 texture_env_combine text). */
static unsigned combine_exact(unsigned env, unsigned k, unsigned c, unsigned t, unsigned t1)
{
    const bool rgb = k < 3;
    if (env == ENV_COMBINE2_RGB || env == ENV_VMODEL_RGB) { /* the texel's alpha is 255 */
        if (!rgb)
            return c;
        env = env == ENV_COMBINE2_RGB ? ENV_COMBINE2 : ENV_VMODEL;
    }
    unsigned scale = 1, product = c * t;
    if (env == ENV_COMBINE2)
        scale = rgb ? 2u : 1u;
    else if (env == ENV_COMBINE4)
        scale = rgb ? 4u : 2u;
    else if (env == ENV_LIGHTMAP)
        product = rgb ? t * t1 : t1 * c, scale = rgb ? 2u : 1u;
    else if (env == ENV_ASCALE2 || env == ENV_ASCALE4)
        scale = rgb ? 1u : env == ENV_ASCALE2 ? 2u : 4u;
    else if (env == ENV_SQUARE2)
        product = rgb ? c * t : t * t, scale = rgb ? 1u : 2u;
    else if (env == ENV_COMBINE8)
        scale = 8;
    else if (env == ENV_SUM_ALONE)
        return !rgb ? c : t + t1 > 255u ? 255u : t + t1;
    else if (env >= ENV_WIDE) { /* round(8 t t1 / 255 (+ c)), x 2 for ENV_FULLBRIGHT2: no tie */
        const unsigned sum = ((env == ENV_FULLBRIGHT2 ? 2u : 8u) * t * t1 +
                              (env == ENV_WIDE ? 0u : 255u * c) + 127u) /
                             255u;
        return !rgb ? c : sum > 255u ? 255u : sum;
    } else if (env == ENV_VMODEL) { /* unit 0's byte, then unit 1's sum or product */
        const unsigned unit0 = ((rgb ? 2u : 1u) * product + 127u) / 255u, sum = unit0 + t1;
        return rgb ? (unit0 > 255u || sum > 255u ? 255u : sum) : (unit0 * t1 + 127u) / 255u;
    } else /* ENV_THREE: round(c t t1 / 255^2), never a tie */
        return (c * t * t1 + 32512u) / 65025u;
    product = (scale * product + 127u) / 255u; /* never a tie */
    return product > 255u ? 255u : product;
}

/* GL_COMBINE MODULATE scaled (RGB_SCALE 2, and 4 with ALPHA_SCALE 2), the lightmap form (unit 0's
 * texel x unit 1's x 2, the alpha unit 1's times the uniform colour's: Quake's world) and three
 * factors, RGB_SCALE 1 with ALPHA_SCALE 2 and 4, and an alpha squared x 2 beside a second source,
 * against GL's value and the F32 program (the same IR x 1.0): every colour byte with every texel
 * byte in each channel, the channels' bytes distinct. The second texel is 7 c + 13 for the colour
 * c: every pair with the first texel, never the colour itself; the lightmap's uniform is the first
 * texel's bytes. A scale of 2 is one SOP2, a product added to itself, rounded once: exact. A scale
 * of 4, a square x 2 beside another source or a third source takes two SOP2s, the first into a
 * temporary: within one step where both round. A scale of 8 doubles the first's result once
 * between them (two sources) or twice (a third source added in or alone in the alpha: QuakeSpasm's
 * wide-lightmap world, its four words pinned): within two steps, the first's rounding doubled
 * twice. A third source alone in the alpha beside a sum needs no doubling: two SOP2s, exact. The
 * byte of a uniform or a smooth COL0 is itself rounded, which a scale of 4 after a texel makes too
 * much: F32 (color_word_rounded). */
static void color_word_combine(void)
{
    static const struct {
        unsigned env, colour, instructions, form, exact; /* exact: the largest error allowed */
        const char *name;
    } forms[] = {
        {ENV_COMBINE2, COLOUR_PACKED, 1, SGX535_FS_COLOR_WORD, 0, "texel x COL0 x 2"},
        {ENV_COMBINE2, COLOUR_UNIFORM, 1, SGX535_FS_COLOR_WORD, 0, "texel x uniform x 2"},
        {ENV_COMBINE2, COLOUR_UNORM, 3, SGX535_FS_COLOR_PACKED_WORD, 0, "texel x F32 COL0 x 2"},
        {ENV_COMBINE4, COLOUR_FLAT, 2, SGX535_FS_COLOR_CHAINED_WORD, 1, "texel x flat COL0 x 4"},
        {ENV_COMBINE4, COLOUR_PACKED, 26, SGX535_FS_COLOR_FLOAT, 0, "texel x COL0 x 4"},
        {ENV_COMBINE4, COLOUR_UNIFORM, 22, SGX535_FS_COLOR_FLOAT, 0, "texel x uniform x 4"},
        {ENV_LIGHTMAP, COLOUR_UNIFORM, 2, SGX535_FS_COLOR_CHAINED_WORD, 0, "lightmap x 2"},
        {ENV_LIGHTMAP, COLOUR_PACKED, 2, SGX535_FS_COLOR_CHAINED_WORD, 0, "lightmap x 2, COL0"},
        {ENV_THREE, COLOUR_PACKED, 2, SGX535_FS_COLOR_CHAINED_WORD, 1, "texel x COL0 x texel"},
        {ENV_THREE, COLOUR_UNIFORM, 2, SGX535_FS_COLOR_CHAINED_WORD, 1, "texel x uniform x texel"},
        {ENV_ASCALE2, COLOUR_PACKED, 1, SGX535_FS_COLOR_WORD, 0, "alpha scale 2"},
        {ENV_ASCALE4, COLOUR_FLAT, 2, SGX535_FS_COLOR_CHAINED_WORD, 1, "alpha scale 4"},
        {ENV_SQUARE2, COLOUR_PACKED, 2, SGX535_FS_COLOR_CHAINED_WORD, 1, "texel alpha squared x 2"},
        {ENV_VMODEL, COLOUR_PACKED, 2, SGX535_FS_COLOR_CHAINED_WORD, 1, "Quake view model"},
        {ENV_VMODEL, COLOUR_UNIFORM, 2, SGX535_FS_COLOR_CHAINED_WORD, 1, "view model, uniform"},
        {ENV_COMBINE2_RGB, COLOUR_PACKED, 1, SGX535_FS_COLOR_WORD, 0, "RGB texel x COL0 x 2"},
        {ENV_VMODEL_RGB, COLOUR_PACKED, 2, SGX535_FS_COLOR_CHAINED_WORD, 1, "view model, RGB"},
        {ENV_COMBINE8, COLOUR_FLAT, 3, SGX535_FS_COLOR_CHAINED_WORD, 2, "texel x flat COL0 x 8"},
        {ENV_WIDE, COLOUR_UNIFORM, 4, SGX535_FS_COLOR_CHAINED_WORD, 2, "wide lightmap x 8"},
        {ENV_WIDE, COLOUR_PACKED, 4, SGX535_FS_COLOR_CHAINED_WORD, 2, "wide lightmap, COL0"},
        {ENV_WIDE_ADD, COLOUR_PACKED, 4, SGX535_FS_COLOR_CHAINED_WORD, 2, "wide lightmap + COL0"},
        {ENV_SUM_ALONE, COLOUR_PACKED, 2, SGX535_FS_COLOR_CHAINED_WORD, 0, "sum, COL0 alpha"},
        {ENV_SUM_ALONE, COLOUR_UNIFORM, 2, SGX535_FS_COLOR_CHAINED_WORD, 0, "sum, uniform alpha"},
    };
    static const unsigned steps[4][2] = {{85, 51}, {37, 101}, {255, 1}, {1, 255}};
    for (unsigned f = 0; f < sizeof(forms) / sizeof(forms[0]); f++) {
        static struct sgx535_fs_variant word, f32;
        struct builder b = {.n = 0}, r = {.n = 0};
        const bool uniform = forms[f].colour == COLOUR_UNIFORM,
                   lightmap = forms[f].env == ENV_LIGHTMAP;
        const uint32_t n = texenv_program(&b, forms[f].env, false, true, false, uniform),
                       nr = texenv_program(&r, forms[f].env, false, true, true, uniform);
        struct sgx535_fs_key key = texenv_key(forms[f].colour);
        unsigned exact_max = 0, f32_max = 0;
        if (forms[f].env == ENV_COMBINE2_RGB || forms[f].env == ENV_VMODEL_RGB)
            key.sampler[0].swizzle[3] = key.sampler[1].swizzle[3] = SGX535_FS_SWIZZLE_ONE;
        CHECK(texenv_link(b.ir, n, &key, NULL, &word) == SGX535_FS_OK &&
              body.color_form == forms[f].form && word.instruction_count == forms[f].instructions);
        CHECK(body.color_doubles ==
              (forms[f].form == SGX535_FS_COLOR_CHAINED_WORD ? forms[f].instructions - 2u : 0u));
        /* a chain past a scale of 2 keeps an F32 COL0 (body_packed): x4 needs no doublings */
        CHECK(forms[f].form != SGX535_FS_COLOR_CHAINED_WORD ||
              (body.color_scale > 2u) ==
                  (forms[f].env == ENV_COMBINE4 || forms[f].env == ENV_ASCALE4 ||
                   forms[f].env == ENV_COMBINE8 || forms[f].env == ENV_WIDE ||
                   forms[f].env == ENV_WIDE_ADD));
        /* QuakeSpasm's wide-lightmap world, word for word (its four instructions): 2 T L, R
         * doubled twice into fresh temporaries, then R alone and the uniform's alpha alone */
        if (forms[f].env == ENV_WIDE && uniform) {
            static const uint32_t w[8] = {0xa0000001u, 0x80800888u, 0x00200000u, 0x81808800u,
                                          0x00400081u, 0x81808800u, 0x30000101u, 0x81840005u};
            CHECK(word.instruction_count == 4u && !memcmp(word.words, w, sizeof(w)));
        }
        CHECK(texenv_link(r.ir, nr, &key, NULL, &f32) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_FLOAT);
        if (dump)
            print_variant(forms[f].name, &word);
        for (unsigned c = 0; c < 256; c++)
            for (unsigned t = 0; t < 256; t += 4)
                for (unsigned s = 0; s < 4; s++) {
                    struct texenv_quad q = {.blend_color = 0};
                    uint32_t got[4], ref[4];
                    for (unsigned p = 0; p < 4; p++) {
                        q.c[p] = spread(c, steps[s][0]), q.t[p] = spread(t + p, steps[s][1]);
                        q.t1[p] = spread(7u * c + 13u + 13u * p, steps[s][0]);
                    }
                    for (unsigned k = 0; k < 4; k++)
                        q.u[k] = (float)byte_at(lightmap ? q.t[0] : q.c[0], k) / 255.0f;
                    if (!texenv_run(&word, &q, got, NULL) || !texenv_run(&f32, &q, ref, NULL)) {
                        CHECK(false);
                        return;
                    }
                    for (unsigned p = 0; p < 4; p++)
                        for (unsigned k = 0; k < 4; k++) {
                            const unsigned x = byte_at(got[p], k),
                                           colour = byte_at(!uniform   ? q.c[p]
                                                            : lightmap ? q.t[0]
                                                                       : q.c[0],
                                                            k),
                                           want = combine_exact(forms[f].env, k, colour,
                                                                byte_at(q.t[p], k),
                                                                byte_at(q.t1[p], k));
                            exact_max = umax(exact_max, (unsigned)abs((int)x - (int)want));
                            f32_max =
                                umax(f32_max, (unsigned)abs((int)x - (int)byte_at(ref[p], k)));
                        }
                }
        CHECK(exact_max <= forms[f].exact && f32_max <= forms[f].exact);
        if (dump)
            printf(
                "%s (%u instructions): every channel's 256x256 bytes, max error vs GL %u, vs the "
                "F32 program %u\n",
                forms[f].name, word.instruction_count, exact_max, f32_max);
    }
    /* an F32 colour beside a third source is packed before the chain; outside the forms: one with a
     * scale of 4 or 8, and a scale of 16 stay F32 */
    {
        static struct sgx535_fs_variant v;
        static const unsigned envs[] = {ENV_LIGHTMAP, ENV_THREE, ENV_VMODEL, ENV_COMBINE4,
                                        ENV_COMBINE8};
        for (unsigned e = 0; e < 5; e++) {
            struct builder b = {.n = 0};
            const uint32_t n = texenv_program(&b, envs[e], false, true, false, false);
            const struct sgx535_fs_key key = texenv_key(COLOUR_UNORM);
            CHECK(texenv_link(b.ir, n, &key, NULL, &v) == SGX535_FS_OK &&
                  body.color_form ==
                      (e < 3 ? SGX535_FS_COLOR_CHAINED_WORD : SGX535_FS_COLOR_FLOAT) &&
                  (e >= 3 || (v.instruction_count == 4u && body.color_scale <= 2u)));
        }
        struct builder b = {.n = 0};
        uint16_t out[4];
        const uint16_t tex =
            add(&b, I(.op = SGX535_FS_TEX, .dim = 2,
                      .src = {add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0)),
                              add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1))}));
        const uint16_t eight = constf(&b, 8.0f), four = constf(&b, 4.0f), two = constf(&b, 2.0f);
        for (unsigned k = 0; k < 4; k++) {
            const uint16_t t = add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex})),
                           c = add(&b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = (uint8_t)k));
            out[k] = op2(&b, SGX535_FS_MUL, op2(&b, SGX535_FS_MUL, t, k < 3 ? eight : two),
                         op2(&b, SGX535_FS_MUL, c, k < 3 ? two : four));
        }
        outputs(&b, out[0], out[1], out[2], out[3]);
        const struct sgx535_fs_key key = texenv_key(COLOUR_PACKED);
        CHECK(texenv_link(b.ir, b.n, &key, NULL, &v) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_FLOAT);
    }
}

/* Colours whose factor is one byte in every channel, and blends of two sources by a third, in the
 * nestings NIR gives them. X, Y and W are the sources: a texel T, unit 1's L or the colour C. */
enum {
    SHAPE_SHARE,
    SHAPE_MIX,
    SHAPE_WRITTEN,
    SHAPE_FMA,
    SHAPE_FUSED,
    SHAPE_OVER,
    SHAPE_ADDS,
    SHAPE_ALONE,
    SHAPE_PRODUCT,
    SHAPE_LIT,
    SHAPES
};
struct shape {
    unsigned op;
    char xyw[4];
};
static uint32_t shape_program(struct builder *b, struct shape rgb, struct shape alpha,
                              bool reference)
{
    uint16_t v[3][4], out[4];
    const uint16_t one = constf(b, 1.0f), half = constf(b, 0.5f), two = constf(b, 2.0f);
    for (unsigned unit = 0; unit < 2; unit++) {
        const uint16_t in = (uint16_t)(1u + unit),
                       tex = add(
                           b, I(.op = SGX535_FS_TEX, .dim = 2, .index = (uint8_t)unit,
                                .src = {add(b, I(.op = SGX535_FS_INPUT, .index = in)),
                                        add(b, I(.op = SGX535_FS_INPUT, .index = in, .comp = 1))}));
        for (unsigned k = 0; k < 4; k++)
            v[unit][k] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex}));
    }
    for (unsigned k = 0; k < 4; k++)
        v[2][k] = add(b, I(.op = SGX535_FS_INPUT, .comp = (uint8_t)k));
    for (unsigned k = 0; k < 4; k++) {
        const struct shape *shape = k < 3 ? &rgb : &alpha;
        const uint16_t *s[3];
        for (unsigned i = 0; i < 3; i++)
            s[i] = v[shape->xyw[i] == 'T' ? 0 : shape->xyw[i] == 'L' ? 1 : 2];
        const uint16_t x = s[0][k], y = s[1][k], weight = s[2][3];
        const uint16_t rest =
            add(b, I(.op = SGX535_FS_ADD, .src = {one, weight}, .mod = {0, SGX535_USE_NEG}));
        switch (shape->op) {
        case SHAPE_ALONE:
            out[k] = x;
            break;
        case SHAPE_PRODUCT:
            out[k] = op2(b, SGX535_FS_MUL, x, y);
            break;
        case SHAPE_LIT: /* X Y + W's own channel */
            out[k] = add(b, I(.op = SGX535_FS_MAD, .src = {x, y, s[2][k]}));
            break;
        case SHAPE_SHARE: /* X W */
            out[k] = op2(b, SGX535_FS_MUL, x, weight);
            break;
        case SHAPE_MIX: /* X + W (Y - X) */
            out[k] =
                add(b, I(.op = SGX535_FS_MAD, .src = {weight,
                                                      add(b, I(.op = SGX535_FS_ADD, .src = {y, x},
                                                               .mod = {0, SGX535_USE_NEG})),
                                                      x}));
            break;
        case SHAPE_WRITTEN: /* X (1 - W) + Y W */
            out[k] =
                add(b, I(.op = SGX535_FS_MAD, .src = {x, rest, op2(b, SGX535_FS_MUL, y, weight)}));
            break;
        case SHAPE_FMA: /* Y W + (X - X W) */
            out[k] = add(b, I(.op = SGX535_FS_MAD,
                              .src = {y, weight,
                                      add(b, I(.op = SGX535_FS_MAD, .src = {x, weight, x},
                                               .mod = {SGX535_USE_NEG}))}));
            break;
        case SHAPE_FUSED: /* X (1 - W) + Y W, the shares swapped and summed apart */
            out[k] = op2(b, SGX535_FS_ADD, op2(b, SGX535_FS_MUL, weight, y),
                         op2(b, SGX535_FS_MUL, rest, x));
            break;
        case SHAPE_OVER: /* Y + X (1 - W) */
            out[k] = add(b, I(.op = SGX535_FS_MAD, .src = {x, rest, y}));
            break;
        default: /* SHAPE_ADDS: X + Y W */
            out[k] = add(b, I(.op = SGX535_FS_MAD, .src = {y, weight, x}));
        }
        if (reference)
            out[k] = op2(b, SGX535_FS_MUL, op2(b, SGX535_FS_MUL, out[k], half), two);
    }
    outputs(b, out[0], out[1], out[2], out[3]);
    return b->n;
}
/* Every shape above over every pair of bytes of X and Y (the third source's bytes hashed from
 * them), the colour in bytes or F32: o0 against the F32 program's (the same IR x 0.5 x 2). A unit of
 * one byte (U8: L8, A8 and I8, by the swizzle) keeps the F32 program. A blend rounds once,
 * whichever number of SOP2s it takes, since the first only moves bytes: the same bytes. A product
 * of three rounds twice: within one step. DEAD: the form needs the alpha unread. */
static void color_word_shapes(void)
{
    enum { A8 = 1, L8, I8 };
    static const struct {
        struct shape rgb;
        uint8_t unit[2], colour, instructions; /* 0: F32 */
        bool dead;                             /* bytes only without the alpha */
        struct shape alpha;                    /* RGB's where empty */
    } forms[] = {
        {{SHAPE_SHARE, "TTL"}, {0, 0}, COLOUR_UNORM, 1, false, {0}},
        {{SHAPE_SHARE, "TTL"}, {0, A8}, COLOUR_UNORM, 0, false, {0}},
        {{SHAPE_SHARE, "TTL"}, {0, I8}, COLOUR_UNORM, 0, false, {0}},
        {{SHAPE_SHARE, "TTL"}, {L8, A8}, COLOUR_UNORM, 0, false, {0}},
        {{SHAPE_SHARE, "TTT"}, {0, 0}, COLOUR_UNORM, 1, false, {0}},
        {{SHAPE_SHARE, "TTC"}, {0, 0}, COLOUR_PACKED, 1, false, {0}},
        {{SHAPE_SHARE, "TTC"}, {0, 0}, COLOUR_UNORM, 3, false, {0}},
        {{SHAPE_SHARE, "CCT"}, {A8, 0}, COLOUR_PACKED, 0, false, {0}},
        {{SHAPE_SHARE, "CCT"}, {A8, 0}, COLOUR_UNORM, 0, false, {0}},
        {{SHAPE_SHARE, "CCT"}, {I8, 0}, COLOUR_PACKED, 0, false, {0}},
        {{SHAPE_MIX, "TLL"}, {0, 0}, COLOUR_UNORM, 1, false, {0}},
        {{SHAPE_WRITTEN, "TLL"}, {0, 0}, COLOUR_UNORM, 1, false, {0}},
        {{SHAPE_FMA, "TLL"}, {0, 0}, COLOUR_UNORM, 1, false, {0}},
        {{SHAPE_FUSED, "TLL"}, {0, 0}, COLOUR_UNORM, 1, false, {0}},
        {{SHAPE_MIX, "TLT"}, {0, 0}, COLOUR_UNORM, 1, false, {0}},
        {{SHAPE_WRITTEN, "TLT"}, {0, 0}, COLOUR_UNORM, 1, false, {0}},
        {{SHAPE_FMA, "TLT"}, {0, 0}, COLOUR_UNORM, 1, false, {0}},
        {{SHAPE_MIX, "CTT"}, {0, 0}, COLOUR_PACKED, 1, false, {0}},
        {{SHAPE_MIX, "CTT"}, {0, 0}, COLOUR_UNORM, 3, false, {0}},
        {{SHAPE_FMA, "CTT"}, {0, 0}, COLOUR_UNORM, 3, false, {0}},
        {{SHAPE_OVER, "TLL"}, {0, 0}, COLOUR_UNORM, 1, false, {0}},
        {{SHAPE_ADDS, "TLL"}, {0, 0}, COLOUR_UNORM, 1, false, {0}},
        {{SHAPE_ADDS, "TLT"}, {0, 0}, COLOUR_UNORM, 1, true, {0}},
        {{SHAPE_MIX, "TLC"}, {0, 0}, COLOUR_PACKED, 2, true, {0}},
        {{SHAPE_WRITTEN, "TLC"}, {0, 0}, COLOUR_PACKED, 2, true, {0}},
        {{SHAPE_FMA, "TLC"}, {0, 0}, COLOUR_PACKED, 2, true, {0}},
        {{SHAPE_FUSED, "TLC"}, {0, 0}, COLOUR_PACKED, 2, true, {0}},
        {{SHAPE_OVER, "TLC"}, {0, 0}, COLOUR_PACKED, 2, true, {0}},
        {{SHAPE_MIX, "TLC"}, {0, 0}, COLOUR_UNORM, 4, true, {0}},
        {{SHAPE_MIX, "TCL"}, {0, I8}, COLOUR_PACKED, 0, false, {0}},
        {{SHAPE_MIX, "TLC"}, {0, 0}, COLOUR_PACKED, 2, false, {SHAPE_ALONE, "TTT"}},
        {{SHAPE_MIX, "TLC"}, {0, 0}, COLOUR_PACKED, 2, false, {SHAPE_ALONE, "LLL"}},
        {{SHAPE_MIX, "TLC"}, {0, 0}, COLOUR_PACKED, 2, false, {SHAPE_ALONE, "CCC"}},
        {{SHAPE_WRITTEN, "TLC"}, {0, 0}, COLOUR_PACKED, 2, false, {SHAPE_ALONE, "TTT"}},
        {{SHAPE_WRITTEN, "TLC"}, {0, 0}, COLOUR_PACKED, 2, false, {SHAPE_ALONE, "LLL"}},
        {{SHAPE_OVER, "TLC"}, {0, 0}, COLOUR_PACKED, 2, false, {SHAPE_ALONE, "TTT"}},
        {{SHAPE_OVER, "TLC"}, {0, 0}, COLOUR_PACKED, 2, false, {SHAPE_ALONE, "LLL"}},
        {{SHAPE_MIX, "TLC"}, {0, 0}, COLOUR_PACKED, 2, false, {SHAPE_SHARE, "TTC"}},
        {{SHAPE_MIX, "TLC"}, {0, 0}, COLOUR_PACKED, 2, false, {SHAPE_SHARE, "LLC"}},
        {{SHAPE_MIX, "TLC"}, {0, 0}, COLOUR_PACKED, 2, true, {SHAPE_PRODUCT, "TLL"}},
    };
    static const uint8_t swizzle[4][4] = {
        {0},
        {SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ZERO,
         SGX535_FS_SWIZZLE_R},
        {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_ONE},
        {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_R},
    };
    for (unsigned f = 0; f < sizeof(forms) / sizeof(forms[0]); f++) {
        static struct sgx535_fs_variant word, f32;
        struct builder b = {.n = 0}, r = {.n = 0};
        const struct shape rgb = forms[f].rgb,
                           alpha = forms[f].alpha.xyw[0] ? forms[f].alpha : forms[f].rgb;
        const uint32_t n = shape_program(&b, rgb, alpha, false),
                       nr = shape_program(&r, rgb, alpha, true);
        struct sgx535_fs_key key = texenv_key(forms[f].colour);
        for (unsigned unit = 0; unit < 2; unit++) {
            memcpy(key.sampler[unit].swizzle, swizzle[forms[f].unit[unit]], 4);
            key.sampler[unit].result =
                forms[f].unit[unit] ? SGX535_FS_RESULT_U8 : SGX535_FS_RESULT_U8X4;
        }
        CHECK(texenv_link(r.ir, nr, &key, NULL, &f32) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_FLOAT);
        for (uint8_t dead = 0; !forms[f].instructions && dead < 2; dead++) {
            key.alpha_dead = dead;
            CHECK(texenv_link(b.ir, n, &key, NULL, &word) == SGX535_FS_OK &&
                  body.color_form == SGX535_FS_COLOR_FLOAT && !body.alpha_dead_bytes);
        }
        if (!forms[f].instructions)
            continue;
        CHECK(texenv_link(b.ir, n, &key, NULL, &word) == SGX535_FS_OK &&
              (body.color_form == SGX535_FS_COLOR_FLOAT) == forms[f].dead &&
              body.alpha_dead_bytes == forms[f].dead);
        key.alpha_dead = forms[f].dead;
        CHECK(texenv_link(b.ir, n, &key, NULL, &word) == SGX535_FS_OK &&
              body.color_form != SGX535_FS_COLOR_FLOAT &&
              word.instruction_count == forms[f].instructions &&
              word.instruction_count < f32.instruction_count);
        if (dump)
            print_variant(rgb.xyw, &word);
        unsigned worst = 0;
        for (unsigned i = 0; i < 65536u; i += 4) {
            struct texenv_quad q = {.blend_color = 0};
            uint32_t got[4], ref[4];
            for (unsigned p = 0; p < 4; p++) {
                const uint32_t x = (i + p) & 255u, y = i >> 8,
                               third = (x * 197u + y * 91u + (x * y >> 5)) & 255u;
                const bool middle = rgb.xyw[2] == 'C' || rgb.xyw[1] == 'C';
                q.t[p] = spread(x, 85), q.t1[p] = spread(y, 37);
                q.c[p] = spread(middle ? third : y, 101);
            }
            if (!texenv_run(&word, &q, got, NULL) || !texenv_run(&f32, &q, ref, NULL)) {
                CHECK(false);
                return;
            }
            for (unsigned p = 0; p < 4; p++)
                for (unsigned k = 0; k < (forms[f].dead ? 3u : 4u); k++)
                    worst = umax(worst,
                                 (unsigned)abs((int)byte_at(got[p], k) - (int)byte_at(ref[p], k)));
        }
        CHECK(!worst);
        if (dump)
            printf("shape %u %s: max error vs the F32 program %u\n", rgb.op, rgb.xyw, worst);
    }
}

/* Random pairs of shapes for RGB and the alpha, over every kind of source, target and discarded
 * alpha: a colour of bytes is the F32 program's (as above), but for a chain's two steps. */
static void color_word_random(void)
{
    unsigned seed = 1, taken[2] = {0, 0}, worst[2] = {0, 0};
    for (unsigned i = 0; i < 20000; i++) {
        static struct sgx535_fs_variant word, f32;
        struct builder b = {.n = 0}, r = {.n = 0};
        struct shape shape[2];
        bool one[2]; /* the unit's alpha reads as 1 */
        for (unsigned j = 0; j < 2; j++) {
            shape[j] = (struct shape){.op = (unsigned)rnd(&seed) % SHAPES};
            for (unsigned k = 0; k < 3; k++)
                shape[j].xyw[k] = "TLC"[rnd(&seed) % 3];
            one[j] = rnd(&seed) % 6 == 3;
        }
        if (rnd(&seed) % 3 == 0)
            shape[1] = shape[0];
        const uint32_t n = shape_program(&b, shape[0], shape[1], false),
                       nr = shape_program(&r, shape[0], shape[1], true);
        struct sgx535_fs_key key = texenv_key(rnd(&seed) % 2 ? COLOUR_PACKED : COLOUR_UNORM);
        for (unsigned unit = 0; unit < 2; unit++)
            key.sampler[unit].swizzle[3] = one[unit] ? SGX535_FS_SWIZZLE_ONE : 0;
        key.alpha_dead = rnd(&seed) & 1;
        CHECK(texenv_link(r.ir, nr, &key, NULL, &f32) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_FLOAT);
        CHECK(texenv_link(b.ir, n, &key, NULL, &word) == SGX535_FS_OK);
        if (body.color_form == SGX535_FS_COLOR_FLOAT)
            continue;
        const bool chain = body.color_form == SGX535_FS_COLOR_CHAINED_WORD;
        taken[chain]++;
        for (unsigned set = 0; set < 8; set++) {
            struct texenv_quad q = {.blend_color = 0};
            uint32_t got[4], ref[4];
            for (unsigned p = 0; p < 4; p++)
                q.c[p] = rnd32(&seed), q.t[p] = rnd32(&seed), q.t1[p] = rnd32(&seed);
            CHECK(texenv_run(&word, &q, got, NULL) && texenv_run(&f32, &q, ref, NULL));
            for (unsigned p = 0; p < 4; p++)
                for (unsigned k = 0; k < (key.alpha_dead ? 3u : 4u); k++)
                    worst[chain] = umax(worst[chain], (unsigned)abs((int)byte_at(got[p], k) -
                                                                    (int)byte_at(ref[p], k)));
        }
    }
    CHECK(taken[0] > 4000 && taken[1] > 800 && !worst[0] && worst[1] <= 2);
    if (dump)
        printf("random colours: %u in one word, max error %u; %u chained, max error %u\n", taken[0],
               worst[0], taken[1], worst[1]);
}

/* The byte forms of values that are no whole bytes: U the uniform colour, V an F32 COL0, T and L
 * the texels. The form rounds U and V to bytes, and a scale multiplies that. */
struct rounded {
    char product[4]; /* the factors, or X, Y and W of a blend */
    uint8_t scale;   /* 0: X W + Y (1 - W), W the alpha */
    char plus;       /* a source added to the product, or 0 */
    uint8_t alpha;   /* the alpha's scale where it is not SCALE, or 0 */
};
static unsigned rounded_scale(const struct rounded *r, unsigned k)
{
    return k == 3 && r->alpha ? r->alpha : r->scale;
}
static uint32_t rounded_program(struct builder *b, const struct rounded *r, bool fog)
{
    uint16_t v[4][4], out[4];
    const uint16_t zero = constf(b, 0.0f), one = constf(b, 1.0f);
    for (unsigned unit = 0; unit < 2; unit++) {
        const uint16_t in = (uint16_t)(1u + unit),
                       tex = add(
                           b, I(.op = SGX535_FS_TEX, .dim = 2, .index = (uint8_t)unit,
                                .src = {add(b, I(.op = SGX535_FS_INPUT, .index = in)),
                                        add(b, I(.op = SGX535_FS_INPUT, .index = in, .comp = 1))}));
        for (unsigned k = 0; k < 4; k++)
            v[unit][k] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex}));
    }
    for (unsigned k = 0; k < 4; k++) {
        v[2][k] = add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(UNIFORM_BASE + k)));
        v[3][k] = add(b, I(.op = SGX535_FS_INPUT, .comp = (uint8_t)k));
    }
    for (unsigned k = 0; k < 4; k++) {
        const uint16_t *s[3] = {0};
        for (unsigned i = 0; r->product[i]; i++)
            s[i] = v[strchr("TLUV", r->product[i]) - "TLUV"];
        if (r->scale) {
            const unsigned scale = rounded_scale(r, k);
            out[k] = s[0][k];
            if (scale > 1)
                out[k] = op2(b, SGX535_FS_MUL, out[k], constf(b, (float)scale));
            for (unsigned i = 1; r->product[i]; i++)
                out[k] = op2(b, SGX535_FS_MUL, out[k], s[i][k]);
            if (r->plus)
                out[k] = op2(b, SGX535_FS_ADD, out[k], v[strchr("TLUV", r->plus) - "TLUV"][k]);
        } else {
            const uint16_t rest =
                add(b, I(.op = SGX535_FS_ADD, .src = {one, s[2][3]}, .mod = {0, SGX535_USE_NEG}));
            out[k] = op2(b, SGX535_FS_ADD, op2(b, SGX535_FS_MUL, s[0][k], s[2][3]),
                         op2(b, SGX535_FS_MUL, s[1][k], rest));
        }
        out[k] = op2(b, SGX535_FS_MIN, op2(b, SGX535_FS_MAX, out[k], zero), one);
    }
    if (fog)
        fog_after(b, out, FOG_LINEAR);
    outputs(b, out[0], out[1], out[2], out[3]);
    return b->n;
}
/* R's value of the sources V[source][channel]. */
static double rounded_value(const struct rounded *r, double v[4][4], unsigned k)
{
    const double *s[3] = {0};
    double x = rounded_scale(r, k);
    for (unsigned i = 0; r->product[i]; i++)
        s[i] = v[strchr("TLUV", r->product[i]) - "TLUV"];
    if (!r->scale)
        x = s[0][k] * s[2][3] + s[1][k] * (1.0 - s[2][3]);
    for (unsigned i = 0; r->scale && r->product[i]; i++)
        x *= s[i][k];
    if (r->plus)
        x += v[strchr("TLUV", r->plus) - "TLUV"][k];
    return x > 1.0 ? 1.0 : x;
}
/* A value in [0, 1] that is no whole byte: anywhere, or near the middle of two bytes. */
static float between_bytes(unsigned *seed)
{
    return (rnd32(seed) & 1u)
               ? (float)(rnd32(seed) % 1000003u) / 1000003.0f
               : ((float)(rnd32(seed) % 255u) + 0.5f + ((rnd32(seed) & 1u) ? 0.01f : -0.01f)) /
                     255.0f;
}
/* The largest error of V, R's program, over random sources: steps of 255 to R's value. */
static unsigned rounded_error(const struct sgx535_fs_variant *v, const struct rounded *r, bool fog,
                              unsigned quads, unsigned *seed)
{
    unsigned worst = 0;
    for (unsigned i = 0; i < quads; i++) {
        struct texenv_quad q = {.blend_color = 0};
        float cf[16], cb[16] = {0}, fogc[4];
        uint32_t got[4];
        for (unsigned p = 0; p < 4; p++) { /* half the texels light: they hide the least */
            q.t[p] = rnd32(seed) | ((i & 1u) ? 0xf0f0f0f0u : 0u);
            q.t1[p] = rnd32(seed) | ((i & 2u) ? 0xf0f0f0f0u : 0u);
            fogc[p] = (i & 4u) ? 0.1f : (float)(rnd32(seed) % 97u) / 64.0f - 0.2f;
        }
        for (unsigned k = 0; k < 16; k++)
            cf[k] = between_bytes(seed);
        for (unsigned k = 0; k < 4; k++) {
            q.u[k] = cb[UNIFORM_BASE + k] = between_bytes(seed);
            cb[FOG_COLOUR + k] = between_bytes(seed);
        }
        cb[FOG_PARAMS] = -1.25f, cb[FOG_PARAMS + 1u] = 1.125f;
        q.cf = cf, q.cb = cb, q.fogc = fog ? fogc : NULL;
        if (!texenv_run(v, &q, got, NULL)) {
            CHECK(false);
            return 255;
        }
        for (unsigned p = 0; p < 4; p++) {
            const double g = (double)fogc[p] * -1.25 + 1.125, f = g < 0 ? 0 : g > 1 ? 1 : g;
            double source[4][4];
            for (unsigned k = 0; k < 4; k++) {
                source[0][k] = byte_at(q.t[p], k) / 255.0;
                source[1][k] = byte_at(q.t1[p], k) / 255.0;
                source[2][k] = (double)q.u[k], source[3][k] = (double)cf[4u * p + k];
            }
            for (unsigned k = 0; k < 4; k++) {
                double x = rounded_value(r, source, k);
                if (fog && k < 3)
                    x = x * f + (double)cb[FOG_COLOUR + k] * (1.0 - f);
                worst = umax(worst, (unsigned)abs((int)byte_at(got[p], k) - (int)lrint(x * 255.0)));
            }
        }
    }
    return worst;
}
/* A scale multiplies what the byte of a uniform or an F32 COL0 loses, so a form that could end more
 * than two steps of 255 off stays F32: red 0.1 x 8 is 204, and 208 from the byte 26. NAMED has the
 * forms on both sides of that bound; then every product of up to three sources by 1, 2, 4 and 8,
 * alone and plus a source, and every blend of two sources by a third: none in bytes is further
 * off, and under fog, whose own bytes add to it, none by more than three. */
static void color_word_rounded(void)
{
    static const struct {
        struct rounded r;
        uint8_t instructions; /* 0: F32 */
    } named[] = {
        /* the alpha has a scale, and so a bound, of its own */
        {{"TU", 1, 0, 2}, 1},   {{"TU", 1, 0, 4}, 0},   {{"U", 1, 0, 0}, 1},
        {{"U", 2, 0, 0}, 1},    {{"U", 4, 0, 0}, 2},    {{"U", 8, 0, 0}, 0},
        {{"TU", 1, 0, 0}, 1},   {{"TU", 2, 0, 0}, 1},   {{"TU", 4, 0, 0}, 0},
        {{"TU", 8, 0, 0}, 0},   {{"UU", 2, 0, 0}, 1},   {{"UU", 4, 0, 0}, 0},
        {{"TU", 2, 'L', 0}, 2}, {{"TU", 4, 'L', 0}, 0}, {{"TLU", 1, 0, 0}, 2},
        {{"TLU", 2, 0, 0}, 2},  {{"TUV", 1, 0, 0}, 4},  {{"TUV", 2, 0, 0}, 0},
        {{"TV", 2, 0, 0}, 3},   {{"TV", 4, 0, 0}, 0},   {{"TLV", 2, 0, 0}, 4},
        {{"TL", 2, 'U', 0}, 2}, {{"TL", 8, 0, 0}, 3},   {{"TL", 8, 'U', 0}, 4},
        {{"TUT", 0, 0, 0}, 1},  {{"VTT", 0, 0, 0}, 3},
    };
    unsigned seed = 1, taken = 0, worst[2] = {0, 0};
    struct sgx535_fs_key key = texenv_key(COLOUR_UNIFORM);
    key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 4, 0}, key.unorm = 1;
    for (unsigned i = 0; i < sizeof(named) / sizeof(named[0]); i++) {
        static struct sgx535_fs_variant v;
        const struct rounded *r = &named[i].r;
        struct builder b = {.n = 0};
        const uint32_t n = rounded_program(&b, r, false);
        CHECK(texenv_link(b.ir, n, &key, NULL, &v) == SGX535_FS_OK &&
              (body.color_form == SGX535_FS_COLOR_FLOAT) == !named[i].instructions &&
              (!named[i].instructions || v.instruction_count == named[i].instructions));
        const unsigned error = rounded_error(&v, r, false, 4000, &seed);
        CHECK(error <= 2);
        if (!r->plus && strchr(r->product, 'U') && (r->scale == 8 || r->alpha == 4)) {
            /* 0.1 x 8, and an alpha of 0.1 x 4 beside 0.1: 102, not the byte 26's 104 */
            struct texenv_quad q = {.t = {~0u, ~0u, ~0u, ~0u}, .u = {0.1f, 0.1f, 0.1f, 0.1f}};
            uint32_t got[4];
            CHECK(texenv_run(&v, &q, got, NULL) &&
                  (r->alpha ? got[0] >> 24 == 102u : got[0] == 0xccccccccu));
        }
        if (dump)
            printf("%s%s x %u%s%c: %s, %u instructions, max error %u\n", r->scale ? "" : "blend ",
                   r->product, r->scale, r->plus ? " + " : "", r->plus ? r->plus : ' ',
                   named[i].instructions ? "bytes" : "F32", v.instruction_count, error);
    }
    for (unsigned i = 0; i < 2u * 125u * 5u * 5u; i++) {
        static const uint8_t scales[5] = {0, 1, 2, 4, 8};
        static struct sgx535_fs_variant v;
        const bool fog = i & 1u;
        const unsigned s[3] = {i / 2u % 5u, i / 10u % 5u, i / 50u % 5u}; /* 0: none */
        struct rounded r = {.scale = scales[i / 250u % 5u], .plus = "\0TLUV"[i / 1250u]};
        struct builder b = {.n = 0};
        if (!s[0] || (!s[1] && s[2]) || (!r.scale && (!s[2] || r.plus)))
            continue;
        for (unsigned k = 0; k < 3 && s[k]; k++)
            r.product[k] = "TLUV"[s[k] - 1u];
        key.varying[3] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, fog, 0};
        key.unorm_fog = fog ? FOG_COLOUR + 1u : 0u;
        const uint32_t n = rounded_program(&b, &r, fog);
        CHECK(texenv_link(b.ir, n, &key, NULL, &v) == SGX535_FS_OK);
        if (body.color_form == SGX535_FS_COLOR_FLOAT)
            continue;
        taken++;
        worst[fog] = umax(worst[fog], rounded_error(&v, &r, fog, 500, &seed));
    }
    CHECK(taken > 300 && worst[0] <= 2 && worst[1] <= 3);
    if (dump)
        printf("%u byte forms of rounded sources: max error %u, under fog %u\n", taken, worst[0],
               worst[1]);
}

/* Fog in bytes whose factor is a uniform product plus the coordinate: the draw makes the product,
 * so the sum is no FMAD of its factors. */
static void color_word_fog_computed(void)
{
    static struct sgx535_fs_program whole;
    struct builder b = {.n = 0};
    texenv_fog = FOG_LINEAR;
    const uint32_t n = texenv_program(&b, ENV_MODULATE, false, true, false, false);
    texenv_fog = -1;
    struct sgx535_fs_key key = texenv_key(COLOUR_PACKED);
    key.varying[3] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 1, 0};
    key.unorm_fog = FOG_COLOUR + 1u;
    unsigned changed = 0;
    for (uint32_t i = 0; i < n; i++) {
        struct sgx535_fs_instruction *m = &b.ir[i], *sum = &b.ir[i];
        if (m->op != SGX535_FS_MUL || b.ir[m->src[0]].op != SGX535_FS_INPUT ||
            b.ir[m->src[0]].index != 3)
            continue;
        while (sum->op != SGX535_FS_ADD)
            sum++;
        CHECK(sum->src[0] == i && b.ir[sum->src[1]].op == SGX535_FS_UNIFORM);
        sum->src[1] = m->src[0], m->src[0] = m->src[1];
        changed++;
    }
    CHECK(changed == 1 && sgx535_fs_compile(b.ir, n, &key, &whole) == SGX535_FS_OK && whole.fog);
    key.compute = 1;
    CHECK(sgx535_fs_compile(b.ir, n, &key, &body) == SGX535_FS_OK && body.fog &&
          body.work.steps == 1 && body.work.step[0].sa && !takes_uniform(&body, FOG_PARAMS));
    CHECK(body.instruction_count <= whole.instruction_count);
}

/* Fog in bytes whose factor is a uniform or arithmetic of uniforms, in each spelling of the blend:
 * a fade of the whole surface. The draw makes the clamp, and the fog colour's share too, so no
 * statement of the program reads f or the fog colour before the pack. Within one step of the F32
 * program without the draw's work. */
static void color_word_fog_of_uniforms(void)
{
    static struct sgx535_fs_variant word, f32;
    static const float factors[] = {-0.3f, 0.0f, 0.2f, 0.5f, 0.9f, 1.0f, 1.4f};
    for (unsigned form = 0; form < 2u * (BLENDS + 1u); form++) {
        const unsigned blend = form / 2u % BLENDS;
        const bool alone = form & 1u;
        struct builder b = {.n = 0};
        texenv_fog = FOG_LINEAR, texenv_fog_blend = blend, texenv_fog_mad = form / 2u == BLENDS;
        const uint32_t n = texenv_program(&b, ENV_MODULATE, false, !blend, false, false);
        texenv_fog = -1, texenv_fog_blend = BLEND_SUM, texenv_fog_mad = false;
        unsigned changed = 0;
        for (uint32_t i = 0; i < n; i++) {
            struct sgx535_fs_instruction *in = &b.ir[i];
            if (in->op == SGX535_FS_INPUT && in->index == 3)
                *in = I(.op = SGX535_FS_UNIFORM, .index = FOG_PARAMS + 2u), changed++;
            if (!alone || in->op != SGX535_FS_MAX || b.ir[in->src[0]].op != SGX535_FS_ADD)
                continue;
            in->src[0] = b.ir[b.ir[in->src[0]].src[0]].src[0], changed++;
        }
        CHECK(changed == 1u + alone);
        struct sgx535_fs_key key = texenv_key(COLOUR_PACKED);
        CHECK(texenv_link(b.ir, n, &key, NULL, &f32) == SGX535_FS_OK && !body.fog);
        float cb[16] = {0};
        cb[FOG_PARAMS] = -1.25f, cb[FOG_PARAMS + 1u] = 1.125f;
        cb[FOG_COLOUR] = 0.1f, cb[FOG_COLOUR + 1u] = 0.7f, cb[FOG_COLOUR + 2u] = 1.0f;
        struct texenv_quad q = {.c = {0xff80c040u, 0x00ffff10u, 0x40302010u, ~0u},
                                .t = {0xffffffffu, 0x80a0c0e0u, 0x12345678u, 0xff000000u},
                                .cb = cb};
        uint32_t want[sizeof(factors) / sizeof(factors[0])][4], got[4];
        for (unsigned x = 0; x < sizeof(factors) / sizeof(factors[0]); x++) {
            cb[FOG_PARAMS + 2u] = factors[x];
            CHECK(texenv_run(&f32, &q, want[x], NULL));
        }
        key.unorm_fog = FOG_COLOUR + 1u, key.compute = 1;
        CHECK(texenv_link(b.ir, n, &key, NULL, &word) == SGX535_FS_OK && body.fog);
        /* the pack clamps, so of a uniform alone the program reads no step */
        CHECK((body.work.steps == 0) == alone);
        unsigned worst = 0;
        for (unsigned x = 0; x < sizeof(factors) / sizeof(factors[0]); x++) {
            cb[FOG_PARAMS + 2u] = factors[x];
            CHECK(texenv_run(&word, &q, got, NULL));
            for (unsigned k = 0; k < 16; k++)
                worst = umax(worst, (unsigned)abs((int)byte_at(got[k / 4u], k & 3u) -
                                                  (int)byte_at(want[x][k / 4u], k & 3u)));
        }
        CHECK(worst <= 1);
        if (dump)
            printf("fog of %s, blend %u: max error %u\n", alone ? "a uniform" : "uniforms",
                   form / 2u, worst);
    }
}

/* Fog in bytes whose factor is a coordinate of a texture read: the fog's statements make it again
 * after the colour, when its register beside the other coordinate may hold something else. The
 * factor is either coordinate, clamped before or after the second read, and the colour a product of
 * two texels, with COL0 or not. Or it is made from the coordinate and work that the draw does, and
 * the second read's coordinates from the first texel, whose register the coordinate must not take.
 * Within two steps of the IR. */
static void color_word_fog_of_coordinate(void)
{
    static const struct sgx535_fs_epilogue_key opaque = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                         .colormask = 15};
    unsigned seed = 1;
    for (unsigned form = 0; form < 16; form++) {
        const unsigned which = form & 1u;
        unsigned worst = 0;
        const bool late = form & 2u, lit = form & 4u, made = form & 8u;
        struct builder b = {.n = 0};
        uint16_t c[2], texel[2][4], f = 0, colour[4];
        const uint16_t zero = constf(&b, 0.0f), one = constf(&b, 1.0f);
        for (unsigned u = 0; u < 2; u++) {
            uint16_t at[2];
            for (unsigned k = 0; k < 2; k++) {
                const uint16_t in =
                    add(&b, I(.op = SGX535_FS_INPUT, .index = (uint16_t)u, .comp = (uint8_t)k));
                const uint16_t w = add(&b, I(.op = SGX535_FS_UNIFORM,
                                             .index = (uint16_t)(made ? 2u * k : 2u * u + k)));
                if (!made)
                    at[k] = op2(&b, SGX535_FS_MUL, in, w);
                else if (u)
                    at[k] = op2(&b, SGX535_FS_ADD, in, texel[0][k]);
                else
                    at[k] = op2(
                        &b, SGX535_FS_ADD, in,
                        op2(&b, SGX535_FS_MUL, w,
                            add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(2u * k + 1u)))));
            }
            const uint16_t read = add(
                &b, I(.op = SGX535_FS_TEX, .index = (uint16_t)u, .dim = 2, .src = {at[0], at[1]}));
            for (unsigned k = 0; k < 4; k++)
                texel[u][k] = add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {read}));
            if (!u)
                c[0] = at[0], c[1] = at[1];
            if (u != late)
                continue;
            f = c[which];
            if (made)
                f = op2(&b, SGX535_FS_ADD, f,
                        op2(&b, SGX535_FS_MUL, add(&b, I(.op = SGX535_FS_UNIFORM, .index = 0)),
                            add(&b, I(.op = SGX535_FS_UNIFORM, .index = 3))));
            f = op2(&b, SGX535_FS_MIN, op2(&b, SGX535_FS_MAX, f, zero), one);
        }
        for (unsigned k = 0; k < 4; k++) {
            colour[k] = op2(&b, SGX535_FS_MUL, texel[0][k], texel[1][k]);
            if (lit)
                colour[k] = op2(&b, SGX535_FS_MUL, colour[k],
                                add(&b, I(.op = SGX535_FS_INPUT, .index = 2, .comp = (uint8_t)k)));
        }
        const uint16_t rest =
            add(&b, I(.op = SGX535_FS_ADD, .src = {one, f}, .mod = {0, SGX535_USE_NEG}));
        for (unsigned k = 0; k < 3; k++)
            colour[k] =
                op2(&b, SGX535_FS_ADD, op2(&b, SGX535_FS_MUL, colour[k], f),
                    op2(&b, SGX535_FS_MUL,
                        add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(12u + k))), rest));
        outputs(&b, colour[0], colour[1], colour[2], colour[3]);
        struct sgx535_fs_key key = key4();
        key.varying[3].interp = SGX535_FS_SMOOTH;
        key.unorm = lit ? 4 : 0;
        key.unorm_fog = 12u + 1u;
        key.compute = made;
        texture_key = &key;
        CHECK(sgx535_fs_compile(b.ir, b.n, &key, &body) == SGX535_FS_OK && body.fog &&
              sgx535_fs_link(&body, &opaque, &variant) == SGX535_FS_OK &&
              (body.work.steps != 0) == made);
        for (unsigned round = 0; round < 50; round++) {
            static struct inputs in;
            static struct sgx535_sim sim;
            uint32_t want[4];
            bool killed[4] = {0};
            memset(&in, 0, sizeof(in));
            for (unsigned k = 0; k < 64; k++)
                in.varying[k / 16u][k / 4u % 4u][k % 4u] = (float)(rnd(&seed) % 1001) / 1000.0f;
            for (unsigned u = 0; u < 16; u++)
                in.uniform[u] = sgx535_sim_bits((float)(rnd(&seed) % 1001) / 1000.0f);
            CHECK(interpret(b.ir, b.n, &in, want, killed));
            load(&sim, &key, &in);
            CHECK(run_variant(&sim));
            for (unsigned k = 0; k < 16; k++)
                worst = umax(worst, (unsigned)abs((int)byte_at(sim.pixel[k / 4u].o[0], k & 3u) -
                                                  (int)byte_at(want[k / 4u], k & 3u)));
        }
        CHECK(worst <= 2);
        if (dump)
            printf("fog of a coordinate, form %u: max error %u\n", form, worst);
    }
}

/* GL's fog after a colour of bytes (fs_emit.c fog_body): each colour form (bytes, an F32 COL0
 * packed, a chain, a uniform) under each fog mode, and an f whose product another statement reads
 * too (no FMAD of it), compiles to the form without fog plus f's statements, the pair and the
 * SOP2, well under the F32 program. Over colour and texel bytes, an F32 COL0 off the byte grid,
 * fog coordinates past both clamps and fog colours at 0, 1, between bytes and random: within one
 * step of the F32 program (the same IR without the key's unorm_fog) and of GL for a colour of
 * bytes, two for an F32 COL0 packed first or a chained colour (f's byte, F's byte and the SOP2's
 * rounding on top of the colour's own step), three for a chain doubled twice (x 8: texel x COL0,
 * and QuakeSpasm's wide-lightmap world with its uniform alpha). The alpha is the form's without
 * fog, byte for byte.
 * Outside the shape (the key's base not the fog colour's, or f from a texel) stays F32. */
static void color_word_fog(unsigned blend)
{
    const unsigned coarse = blend ? 3 : 1; /* steps of the colour and texel bytes */
    static const struct {
        unsigned env, colour, form;
        const char *name;
    } forms[] = {
        {ENV_COMBINE2, COLOUR_PACKED, SGX535_FS_COLOR_WORD, "texel x COL0 x 2"},
        {ENV_COMBINE2, COLOUR_UNORM, SGX535_FS_COLOR_PACKED_WORD, "texel x F32 COL0 x 2"},
        {ENV_MODULATE, COLOUR_UNORM, SGX535_FS_COLOR_PACKED_WORD, "texel x F32 COL0"},
        {ENV_COLOUR, COLOUR_UNORM, SGX535_FS_COLOR_PACKED_WORD, "F32 COL0"},
        {ENV_COMBINE4, COLOUR_FLAT, SGX535_FS_COLOR_CHAINED_WORD, "texel x flat COL0 x 4"},
        {ENV_MODULATE, COLOUR_UNIFORM, SGX535_FS_COLOR_WORD, "texel x uniform"},
        {ENV_COMBINE8, COLOUR_FLAT, SGX535_FS_COLOR_CHAINED_WORD, "texel x flat COL0 x 8"},
        {ENV_WIDE, COLOUR_UNIFORM, SGX535_FS_COLOR_CHAINED_WORD, "wide lightmap x 8"},
    };
    static const char *const modes[] = {"LINEAR", "EXP", "EXP2", "shared product"};
    /* f's statements and the pair and the SOP2 beyond the form without fog: LINEAR one FMAD */
    static const unsigned extra[] = {4, 5, 6, 6};
    /* LINEAR from 0.1 to 0.9 (p.x, p.y); EXP and EXP2 of density 2 (p.z, p.w) */
    static const float params[4] = {-1.25f, 1.125f, 2.8853901f, 2.4022448f};
    static const unsigned steps[4][2] = {{85, 51}, {37, 101}, {255, 1}, {1, 255}};
    for (unsigned mode = 0; mode < (blend ? 2 : 4); mode++)
        for (unsigned f = 0; f < sizeof(forms) / sizeof(forms[0]); f++) {
            static struct sgx535_fs_variant word, f32, plain;
            struct builder b = {.n = 0}, w = {.n = 0};
            const bool uniform = forms[f].colour == COLOUR_UNIFORM,
                       unorm = forms[f].colour == COLOUR_UNORM;
            texenv_fog = (int)mode, texenv_fog_blend = blend;
            /* mix() after an unclamped product fuses it into its sums */
            const uint32_t n = texenv_program(&b, forms[f].env, false, !blend, false, uniform);
            texenv_fog = -1, texenv_fog_blend = BLEND_SUM;
            const uint32_t nw = texenv_program(&w, forms[f].env, false, true, false, uniform);
            struct sgx535_fs_key key = texenv_key(forms[f].colour);
            const struct sgx535_fs_key plain_key = key;
            key.varying[3] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 1, 0};
            key.unorm_fog = FOG_COLOUR + 1u;
            CHECK(sgx535_fs_fog_uniform(b.ir, n) == (int32_t)FOG_COLOUR &&
                  sgx535_fs_fog_uniform(w.ir, nw) == -1);
            uint8_t channels;
            CHECK(!uniform ||
                  sgx535_fs_color_uniform(b.ir, n, &channels, NULL) == (int32_t)UNIFORM_BASE);
            /* an F32 COL0 alone: F32 without fog, its two packs with it */
            CHECK(texenv_link(w.ir, nw, &plain_key, NULL, &plain) == SGX535_FS_OK &&
                  body.color_form ==
                      (forms[f].env == ENV_COLOUR ? SGX535_FS_COLOR_FLOAT : forms[f].form));
            CHECK(texenv_link(b.ir, n, &key, NULL, &word) == SGX535_FS_OK && body.fog &&
                  body.color_form == forms[f].form);
            CHECK(word.instruction_count ==
                  (forms[f].env == ENV_COLOUR ? 2u : plain.instruction_count) + extra[mode]);
            key.unorm_fog = 0;
            CHECK(texenv_link(b.ir, n, &key, NULL, &f32) == SGX535_FS_OK && !body.fog &&
                  body.color_form == SGX535_FS_COLOR_FLOAT);
            /* the F32 program of a mix() is up to three instructions shorter than the sum's */
            CHECK(word.instruction_count + (blend ? 1u : 4u) <= f32.instruction_count);
            if (dump)
                print_variant(forms[f].name, &word);
            unsigned f32_max = 0, gl_max = 0, alpha_off = 0;
            for (unsigned c = 0; c < 256; c += 5 * coarse)
                for (unsigned t = 0; t < 256; t += 8 * coarse)
                    for (unsigned set = 0; set < 6; set++) {
                        struct texenv_quad q = {.blend_color = 0};
                        float fogc[4], cb[16] = {0}, cf[16];
                        uint32_t got[4], ref[4], base[4];
                        for (unsigned p = 0; p < 4; p++) {
                            q.c[p] = spread(c, steps[set & 3u][0]);
                            q.t[p] = spread(t + p, steps[set & 3u][1]);
                            q.t1[p] = spread(7u * c + 13u + 13u * p, steps[set & 3u][0]);
                            fogc[p] =
                                (float)((c * 7u + t * 3u + 29u * p + 11u * set) % 97u) / 64.0f -
                                0.2f; /* -0.2 to 1.3: both clamps of LINEAR, past 1 of EXP */
                            for (unsigned k = 0; k < 4; k++) { /* off the grid by -0.5 to 0.5 */
                                const float x =
                                    ((float)byte_at(q.c[p], k) +
                                     (float)((c * 13u + t * 7u + p * 5u + k * 3u + set) % 97u) /
                                         96.0f -
                                     0.5f) /
                                    255.0f;
                                cf[4u * p + k] = x < 0.0f ? 0.0f : x > 1.0f ? 1.0f : x;
                            }
                        }
                        for (unsigned k = 0; k < 4; k++) {
                            q.u[k] = cb[UNIFORM_BASE + k] = (float)byte_at(q.c[0], k) / 255.0f;
                            cb[FOG_PARAMS + k] = params[k];
                            cb[FOG_COLOUR + k] =
                                k == 3     ? 1.0f
                                : set == 0 ? 0.0f
                                : set == 1 ? 1.0f
                                : set == 2
                                    ? 0.1f * (float)(5u + k) /* between bytes */
                                    : (float)((c * 37u + 91u * k + 13u * set) % 1000u) / 999.0f;
                        }
                        q.fogc = fogc, q.cb = cb, q.cf = unorm ? cf : NULL;
                        if (!texenv_run(&word, &q, got, NULL) || !texenv_run(&f32, &q, ref, NULL)) {
                            CHECK(false);
                            return;
                        }
                        q.fogc = NULL, q.cb = NULL;
                        CHECK(texenv_run(&plain, &q, base, NULL));
                        for (unsigned p = 0; p < 4; p++) {
                            const double x = (double)fogc[p],
                                         g = mode == FOG_SHARED   ? x * params[1] * (1.0 + x)
                                             : mode == FOG_LINEAR ? x * params[0] + params[1]
                                             : mode == FOG_EXP
                                                 ? exp2(-x * params[2])
                                                 : exp2(-(x * params[3]) * (x * params[3])),
                                         factor = g < 0.0   ? 0.0
                                                  : g > 1.0 ? 1.0
                                                            : g,
                                         fog = fog_weighs_fog(blend) ? 1.0 - factor : factor;
                            for (unsigned k = 0; k < 4; k++) {
                                const unsigned got_k = byte_at(got[p], k),
                                               colour = byte_at(uniform ? q.c[0] : q.c[p], k),
                                               exact = forms[f].env == ENV_MODULATE
                                                           ? texenv_exact(ENV_MODULATE, k, colour,
                                                                          byte_at(q.t[p], k))
                                                           : combine_exact(forms[f].env, k, colour,
                                                                           byte_at(q.t[p], k),
                                                                           byte_at(q.t1[p], k));
                                /* an F32 COL0: GL's colour stage on its value, not on bytes */
                                const double scale =
                                                 forms[f].env == ENV_COMBINE2 && k < 3 ? 2.0 : 1.0,
                                             texel = forms[f].env == ENV_COLOUR
                                                         ? 1.0
                                                         : byte_at(q.t[p], k) / 255.0,
                                             stage = texel * (double)cf[4u * p + k] * scale,
                                             colour_v = !unorm      ? exact / 255.0
                                                        : stage > 1 ? 1.0
                                                                    : stage,
                                             v = k == 3 ? colour_v
                                                        : colour_v * fog +
                                                              cb[FOG_COLOUR + k] * (1.0 - fog);
                                const unsigned want = (unsigned)lrint(v * 255.0);
                                f32_max = umax(f32_max,
                                               (unsigned)abs((int)got_k - (int)byte_at(ref[p], k)));
                                gl_max = umax(gl_max, (unsigned)abs((int)got_k - (int)want));
                                alpha_off += k == 3 && got_k != byte_at(base[p], 3);
                            }
                        }
                    }
            /* a chain doubled twice (x 8): its two steps and f's and F's bytes */
            const unsigned bound = forms[f].env == ENV_COMBINE8 || forms[f].env == ENV_WIDE ? 3u
                                   : unorm || forms[f].form == SGX535_FS_COLOR_CHAINED_WORD ? 2u
                                                                                            : 1u;
            CHECK(f32_max <= bound && gl_max <= bound && alpha_off == 0);
            if (dump)
                printf(
                    "%s, fog %s, blend %u (%u instructions, F32 %u): max error vs the F32 program "
                    "%u, vs GL %u alpha %u\n",
                    forms[f].name, modes[mode], blend, word.instruction_count,
                    f32.instruction_count, f32_max, gl_max, alpha_off);
        }
    /* outside the shape: the key's base one dword off, f from a texel's alpha */
    {
        static struct sgx535_fs_variant v;
        struct builder b = {.n = 0};
        texenv_fog = FOG_LINEAR, texenv_fog_blend = blend;
        const uint32_t n = texenv_program(&b, ENV_COMBINE2, false, true, false, false);
        texenv_fog = -1, texenv_fog_blend = BLEND_SUM;
        struct sgx535_fs_key key = texenv_key(COLOUR_UNORM);
        key.varying[3] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 1, 0};
        key.unorm_fog = FOG_COLOUR + 2u;
        CHECK(texenv_link(b.ir, n, &key, NULL, &v) == SGX535_FS_OK && !body.fog &&
              body.color_form == SGX535_FS_COLOR_FLOAT);
        /* the fog coordinate replaced by the texel's alpha */
        uint16_t alpha = 0xffffu;
        for (uint32_t i = 0; i < n; i++)
            if (b.ir[i].op == SGX535_FS_TEXC && b.ir[i].comp == 3)
                alpha = (uint16_t)i;
            else if (b.ir[i].op == SGX535_FS_INPUT && b.ir[i].index == 3)
                b.ir[i] = I(.op = SGX535_FS_MOV, .src = {alpha});
        key.unorm_fog = FOG_COLOUR + 1u;
        CHECK(alpha != 0xffffu && sgx535_fs_fog_uniform(b.ir, n) == -1 &&
              texenv_link(b.ir, n, &key, NULL, &v) == SGX535_FS_OK && !body.fog &&
              body.color_form == SGX535_FS_COLOR_FLOAT);
    }
    if (!blend)
        return;
    /* nor is a mix() of an unclamped f, or whose difference is a sum or takes away another value */
    for (unsigned change = 0; change < 6; change++) {
        static struct sgx535_fs_variant v;
        struct builder b = {.n = 0};
        texenv_fog = FOG_LINEAR, texenv_fog_blend = blend;
        const uint32_t n = texenv_program(&b, ENV_MODULATE, false, change & 1u, false, false);
        texenv_fog = -1, texenv_fog_blend = BLEND_SUM;
        struct sgx535_fs_key key = texenv_key(COLOUR_UNORM);
        key.varying[3] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 1, 0};
        key.unorm_fog = FOG_COLOUR + 1u;
        CHECK(sgx535_fs_fog_uniform(b.ir, n) == (int32_t)FOG_COLOUR);
        unsigned changed = 0;
        uint16_t f = 0xffffu;
        for (uint32_t i = 0; i < n; i++)
            if (b.ir[i].op == SGX535_FS_INPUT && b.ir[i].index == 3)
                f = (uint16_t)i;
        for (uint32_t i = f; i < n; i++) {
            struct sgx535_fs_instruction *in = &b.ir[i];
            if (change < 2 && in->op == SGX535_FS_MIN)
                *in = I(.op = SGX535_FS_MOV, .src = {in->src[0]}), changed++;
            else if (change >= 2 && in->op != SGX535_FS_MIN && in->op != SGX535_FS_MAX)
                for (unsigned j = 0; j < sgx535_fs_sources(in); j++)
                    if (in->mod[j] == SGX535_USE_NEG &&
                        b.ir[in->src[0]].op != SGX535_FS_CONST) { /* 1 - f stays */
                        if (change < 4)
                            in->mod[j] = 0;
                        else
                            in->src[j] = f;
                        changed++;
                    }
        }
        CHECK(f != 0xffffu && changed && sgx535_fs_fog_uniform(b.ir, n) == -1 &&
              texenv_link(b.ir, n, &key, NULL, &v) == SGX535_FS_OK && !body.fog &&
              body.color_form == SGX535_FS_COLOR_FLOAT);
    }
}

/* Fog over a colour that can pass 1 and that the IR does not clamp to 1 (st's fog after a
 * colour sum, an ARB program's or GLSL's colour): GL blends the whole value, clamp(C f + F (1 -
 * f)), and the SOP2 would cut C at 1 first, so the program is the F32 one (the key's unorm_fog
 * changes nothing) and its bytes are GL's within one step where C passes 1. That holds without
 * a clamp and with the MAX 0 alone; the MIN 1 alone, and the two in either order, keep fog in
 * bytes, with the words of Mesa's clamp. Each colour form that can pass 1 (a product x 2 of a
 * packed, an F32 and a uniform colour, x 4, a lone texel x 2, a sum, a product plus a texel),
 * LINEAR, EXP and EXP2, the blend as ADD and as st's MAD. A product of scale 1 needs no clamp
 * for fog in bytes; without fog the unclamped colour stays in bytes (the target cuts it). */
static void color_word_fog_unclamped(unsigned blend)
{
    const unsigned coarse = blend ? 3 : 1;
    static const struct {
        unsigned env, colour, form, mode;
        bool mad;
        const char *name;
    } forms[] = {
        {ENV_COMBINE2, COLOUR_PACKED, SGX535_FS_COLOR_WORD, FOG_LINEAR, false, "texel x COL0 x 2"},
        {ENV_COMBINE2, COLOUR_PACKED, SGX535_FS_COLOR_WORD, FOG_LINEAR, true,
         "texel x COL0 x 2, MAD"},
        /* what a device draws: body_packed leaves a fogged COL0 in F32 */
        {ENV_COMBINE2, COLOUR_UNORM, SGX535_FS_COLOR_PACKED_WORD, FOG_LINEAR, false,
         "texel x F32 COL0 x 2"},
        {ENV_COMBINE2, COLOUR_UNORM, SGX535_FS_COLOR_PACKED_WORD, FOG_LINEAR, true,
         "texel x F32 COL0 x 2, MAD"},
        {ENV_COMBINE2, COLOUR_UNORM, SGX535_FS_COLOR_PACKED_WORD, FOG_EXP, false,
         "texel x F32 COL0 x 2, EXP"},
        {ENV_COMBINE2, COLOUR_UNORM, SGX535_FS_COLOR_PACKED_WORD, FOG_EXP2, false,
         "texel x F32 COL0 x 2, EXP2"},
        {ENV_COMBINE2, COLOUR_UNIFORM, SGX535_FS_COLOR_WORD, FOG_LINEAR, false,
         "texel x uniform x 2"},
        {ENV_COMBINE4, COLOUR_FLAT, SGX535_FS_COLOR_CHAINED_WORD, FOG_LINEAR, false,
         "texel x flat COL0 x 4"},
        {ENV_TEXEL2, COLOUR_PACKED, SGX535_FS_COLOR_WORD, FOG_LINEAR, false, "texel x 2"},
        {ENV_ADD, COLOUR_PACKED, SGX535_FS_COLOR_WORD, FOG_LINEAR, false, "texel + COL0"},
        {ENV_VMODEL, COLOUR_PACKED, SGX535_FS_COLOR_CHAINED_WORD, FOG_LINEAR, false,
         "texel x COL0 x 2 + texel 1"},
    };
    /* LINEAR from 0.1 to 0.9 (p.x, p.y); EXP and EXP2 of density 2 (p.z, p.w) */
    static const float params[4] = {-1.25f, 1.125f, 2.8853901f, 2.4022448f};
    for (unsigned f = 0; f < sizeof(forms) / sizeof(forms[0]); f++) {
        static struct sgx535_fs_variant clamped, word, f32, plain;
        struct builder b = {.n = 0}, w = {.n = 0};
        const unsigned env = forms[f].env, mode = forms[f].mode;
        const bool uniform = forms[f].colour == COLOUR_UNIFORM;
        struct sgx535_fs_key key = texenv_key(forms[f].colour);
        const struct sgx535_fs_key plain_key = key;
        key.varying[3] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 1, 0};
        key.unorm_fog = FOG_COLOUR + 1u;
        texenv_fog = (int)mode, texenv_fog_mad = forms[f].mad, texenv_fog_blend = blend;
        const uint32_t n = texenv_program(&b, env, false, true, false, uniform);
        /* Mesa's clamp: fog in bytes */
        CHECK(sgx535_fs_fog_uniform(b.ir, n) == (int32_t)FOG_COLOUR &&
              texenv_link(b.ir, n, &key, NULL, &clamped) == SGX535_FS_OK && body.fog &&
              body.color_form == forms[f].form);
        /* the MIN 1 alone, and inside the MAX 0: the same words */
        for (unsigned last = LAST_MIN; last <= LAST_MIN_MAX; last++) {
            struct builder m = {.n = 0};
            texenv_last = last;
            const uint32_t nm = texenv_program(&m, env, false, true, false, uniform);
            CHECK(texenv_link(m.ir, nm, &key, NULL, &word) == SGX535_FS_OK && body.fog &&
                  body.color_form == forms[f].form &&
                  word.instruction_count == clamped.instruction_count &&
                  !memcmp(word.words, clamped.words,
                          2u * sizeof(word.words[0]) * word.instruction_count));
        }
        /* no clamp without fog: bytes */
        texenv_fog = -1, texenv_last = LAST_NONE;
        const uint32_t nw = texenv_program(&w, env, false, true, false, uniform);
        CHECK(texenv_link(w.ir, nw, &plain_key, NULL, &plain) == SGX535_FS_OK &&
              body.color_form == forms[f].form);
        /* no clamp, and the MAX 0 alone, under fog: the F32 program, GL's bytes */
        for (unsigned last = LAST_NONE; last <= LAST_MAX; last++) {
            struct builder u = {.n = 0};
            texenv_fog = (int)mode, texenv_last = last;
            const uint32_t nu = texenv_program(&u, env, false, true, false, uniform);
            key.unorm_fog = FOG_COLOUR + 1u;
            CHECK(sgx535_fs_fog_uniform(u.ir, nu) == (int32_t)FOG_COLOUR &&
                  texenv_link(u.ir, nu, &key, NULL, &word) == SGX535_FS_OK && !body.fog &&
                  body.color_form == SGX535_FS_COLOR_FLOAT);
            key.unorm_fog = 0;
            CHECK(texenv_link(u.ir, nu, &key, NULL, &f32) == SGX535_FS_OK &&
                  word.instruction_count == f32.instruction_count &&
                  !memcmp(word.words, f32.words,
                          2u * sizeof(word.words[0]) * word.instruction_count));
            if (dump)
                print_variant(forms[f].name, &word);
            unsigned gl_max = 0, past = 0, cut_max = 0;
            for (unsigned c = 0; c < 256; c += 5 * coarse)
                for (unsigned t = 0; t < 256; t += 8 * coarse)
                    for (unsigned set = 0; set < 4; set++) {
                        struct texenv_quad q = {.blend_color = 0};
                        float fogc[4], cb[16] = {0}, cf[16];
                        uint32_t got[4];
                        for (unsigned p = 0; p < 4; p++) {
                            q.c[p] = spread(c, 37u + set);
                            q.t[p] = spread(t + p, 101u);
                            q.t1[p] = spread(c + 3u * t + p, 85u);
                            fogc[p] =
                                (float)((c * 7u + t * 3u + 29u * p + 11u * set) % 97u) / 64.0f -
                                0.2f;
                            for (unsigned k = 0; k < 4; k++)
                                cf[4u * p + k] = (float)byte_at(q.c[p], k) / 255.0f;
                        }
                        for (unsigned k = 0; k < 4; k++) {
                            q.u[k] = cb[UNIFORM_BASE + k] = (float)byte_at(q.c[0], k) / 255.0f;
                            cb[FOG_PARAMS + k] = params[k];
                            cb[FOG_COLOUR + k] = k == 3     ? 1.0f
                                                 : set == 0 ? 0.0f
                                                 : set == 1 ? 1.0f
                                                            : 0.1f * (float)(set + k);
                        }
                        q.fogc = fogc, q.cb = cb, q.cf = cf;
                        if (!texenv_run(&word, &q, got, NULL)) {
                            CHECK(false);
                            return;
                        }
                        for (unsigned p = 0; p < 4; p++) {
                            const double x = (double)fogc[p],
                                         g = mode == FOG_LINEAR ? x * params[0] + params[1]
                                             : mode == FOG_EXP
                                                 ? exp2(-x * params[2])
                                                 : exp2(-(x * params[3]) * (x * params[3])),
                                         factor = g < 0.0   ? 0.0
                                                  : g > 1.0 ? 1.0
                                                            : g,
                                         fog = fog_weighs_fog(blend) ? 1.0 - factor : factor;
                            for (unsigned k = 0; k < 3; k++) {
                                const double cv = byte_at(uniform ? q.c[0] : q.c[p], k) / 255.0,
                                             tv = byte_at(q.t[p], k) / 255.0,
                                             t1 = byte_at(q.t1[p], k) / 255.0,
                                             unit0 = 2.0 * cv * tv > 1.0 ? 1.0 : 2.0 * cv * tv,
                                             colour = env == ENV_ADD        ? cv + tv
                                                      : env == ENV_VMODEL   ? unit0 + t1
                                                      : env == ENV_TEXEL2   ? 2.0 * tv
                                                      : env == ENV_COMBINE4 ? 4.0 * cv * tv
                                                                            : 2.0 * cv * tv,
                                             rest = cb[FOG_COLOUR + k] * (1.0 - fog),
                                             v = colour * fog + rest,
                                             cut = (colour > 1.0 ? 1.0 : colour) * fog + rest;
                                const unsigned want = (unsigned)lrint((v > 1.0 ? 1.0 : v) * 255.0),
                                               was = (unsigned)lrint(cut * 255.0);
                                gl_max = umax(gl_max,
                                              (unsigned)abs((int)byte_at(got[p], k) - (int)want));
                                past += colour > 1.0 && fog > 0.0;
                                cut_max = umax(cut_max, (unsigned)abs((int)was - (int)want));
                            }
                        }
                    }
            /* the quads pass 1 and the cut colour would be far off there */
            CHECK(gl_max <= 1u && past > 1000u && cut_max > 64u);
            if (dump)
                printf("%s, %s under fog (F32, %u instructions): max error vs GL %u; the colour "
                       "cut at 1 first would be off by up to %u (%u channels past 1)\n",
                       forms[f].name, last == LAST_NONE ? "unclamped" : "MAX 0 alone",
                       word.instruction_count, gl_max, cut_max, past);
        }
        texenv_fog = -1, texenv_fog_mad = false, texenv_last = LAST_CLAMP;
        texenv_fog_blend = BLEND_SUM;
    }
    /* a product of scale 1 never passes 1: fog in bytes without the clamp */
    {
        static struct sgx535_fs_variant v;
        struct builder b = {.n = 0};
        texenv_fog = FOG_LINEAR, texenv_last = LAST_NONE, texenv_fog_blend = blend;
        const uint32_t n = texenv_program(&b, ENV_MODULATE, false, false, false, false);
        texenv_fog = -1, texenv_last = LAST_CLAMP, texenv_fog_blend = BLEND_SUM;
        struct sgx535_fs_key key = texenv_key(COLOUR_PACKED);
        key.varying[3] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 1, 0};
        key.unorm_fog = FOG_COLOUR + 1u;
        CHECK(texenv_link(b.ir, n, &key, NULL, &v) == SGX535_FS_OK && body.fog &&
              body.color_form == SGX535_FS_COLOR_WORD);
    }
}

/* An F32 colour between the bytes, distinct per channel: packed first, the product is at most
 * one step from the F32 program's (GL 2.1 2.14.9 lets the colour hold the target's precision). */
static void color_word_f32_colour(void)
{
    static struct sgx535_fs_variant unorm, f32;
    struct builder b = {.n = 0};
    const uint32_t n = texenv_program(&b, ENV_MODULATE, false, false, false, false);
    const struct sgx535_fs_key ku = texenv_key(COLOUR_UNORM), kf = texenv_key(COLOUR_F32);
    unsigned worst = 0;
    CHECK(texenv_link(b.ir, n, &ku, NULL, &unorm) == SGX535_FS_OK &&
          texenv_link(b.ir, n, &kf, NULL, &f32) == SGX535_FS_OK);
    for (unsigned c = 0; c <= 255u * 8u; c++)
        for (unsigned t = 0; t < 256; t += 4) {
            struct sgx535_sim sim[2];
            const struct sgx535_fs_variant *v[2] = {&unorm, &f32};
            for (unsigned i = 0; i < 2; i++) {
                memset(&sim[i], 0, sizeof(sim[i]));
                for (unsigned p = 0; p < 4; p++)
                    for (uint32_t j = 0; j < v[i]->iteration_count; j++) {
                        const struct sgx535_fs_iteration *it = &v[i]->iteration[j];
                        for (unsigned k = 0; k < it->dwords; k++)
                            sim[i].pixel[p].pa[it->pa + k] =
                                it->texture ? spread(t + p, 67)
                                            : sgx535_sim_bits((float)((c + 613u * k) % 2041u) /
                                                              (255.0f * 8.0f));
                    }
                CHECK(sgx535_sim_run(&sim[i], v[i]->words, v[i]->instruction_count));
            }
            for (unsigned p = 0; p < 4; p++)
                for (unsigned k = 0; k < 4; k++)
                    worst = umax(worst, (unsigned)abs((int)byte_at(sim[0].pixel[p].o[0], k) -
                                                      (int)byte_at(sim[1].pixel[p].o[0], k)));
        }
    CHECK(worst == 1);
    if (dump)
        printf("modulate, F32 colour on 1/8 steps: max error vs the F32 program %u\n", worst);
    /* the uniform colour between the bytes: packed by the draw, as near */
    {
        static struct sgx535_fs_variant word, reference;
        struct builder u = {.n = 0};
        const uint32_t nu = texenv_program(&u, ENV_MODULATE, false, false, false, true);
        struct sgx535_fs_key key = texenv_key(COLOUR_UNIFORM);
        unsigned uniform_worst = 0;
        CHECK(texenv_link(u.ir, nu, &key, NULL, &word) == SGX535_FS_OK &&
              word.instruction_count == 1u);
        key.unorm_uniform = 0;
        CHECK(texenv_link(u.ir, nu, &key, NULL, &reference) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_FLOAT);
        for (unsigned c = 0; c <= 255u * 8u; c++)
            for (unsigned t = 0; t < 256; t += 4) {
                struct texenv_quad q = {.blend_color = 0};
                uint32_t got[4], ref[4];
                for (unsigned p = 0; p < 4; p++)
                    q.t[p] = spread(t + p, 67);
                for (unsigned k = 0; k < 4; k++)
                    q.u[k] = (float)((c + 613u * k) % 2041u) / (255.0f * 8.0f);
                CHECK(texenv_run(&word, &q, got, NULL) && texenv_run(&reference, &q, ref, NULL));
                for (unsigned p = 0; p < 4; p++)
                    for (unsigned k = 0; k < 4; k++)
                        uniform_worst = umax(uniform_worst, (unsigned)abs((int)byte_at(got[p], k) -
                                                                          (int)byte_at(ref[p], k)));
            }
        CHECK(uniform_worst == 1);
        if (dump)
            printf("modulate, uniform colour on 1/8 steps: max error vs the F32 program %u\n",
                   uniform_worst);
    }
}

/* V, the byte form of B's program under KEY, against its F32 form (no unorm): the texture unit is
 * asked the same, a pixel is discarded alike, and the colours are the same bytes. */
static void color_word_same_reads(const struct builder *b, const struct sgx535_fs_key *key,
                                  const struct sgx535_fs_variant *v)
{
    static struct sgx535_fs_variant f32;
    struct sgx535_fs_key plain = *key;
    unsigned seed = 11, killed = 0;
    plain.unorm = 0;
    CHECK(texenv_link(b->ir, b->n, &plain, NULL, &f32) == SGX535_FS_OK &&
          body.color_form == SGX535_FS_COLOR_FLOAT && v->instruction_count < f32.instruction_count);
    for (unsigned i = 0; i < 4096; i++) {
        struct container_reads got_reads = {0}, ref_reads;
        struct texenv_quad q = {.blend_color = 0};
        uint32_t got[4], ref[4];
        bool dw[4], dr[4];
        for (unsigned p = 0; p < 4; p++) {
            q.c[p] = rnd32(&seed), q.t[p] = rnd32(&seed), q.t1[p] = rnd32(&seed);
            for (unsigned k = 0; k < 2; k++)
                got_reads.at[p][k] = (float)(rnd32(&seed) >> 8 & 255u) / 256.0f;
        }
        ref_reads = got_reads;
        q.container = &got_reads;
        CHECK(texenv_run(v, &q, got, dw));
        q.container = &ref_reads;
        CHECK(texenv_run(&f32, &q, ref, dr));
        CHECK(got_reads.count == ref_reads.count &&
              !memcmp(got_reads.read, ref_reads.read, sizeof(ref_reads.read)));
        for (unsigned p = 0; p < 4; p++) {
            CHECK(dw[p] == dr[p] && (dw[p] || got[p] == ref[p]));
            killed += dw[p];
        }
    }
    bool kills = false;
    for (uint32_t i = 0; i < b->n; i++)
        kills |= b->ir[i].op == SGX535_FS_KILL;
    CHECK(kills == (killed != 0) && killed < 4u * 4096u);
}
/* Programs whose colour is a product of a texel and the colour, in bytes, beside statements that
 * stay F32: coordinates computed in the shader, a discard by the same or another texel's alpha,
 * by a compare alone (p1) or by two (the flag), and both. Only the statements the discard
 * and the read need are made: the exact instructions, and the F32 program's pixels. */
static void color_word_statements(void)
{
    enum { DEPENDENT = 1, KILL = 2, KILL_OTHER = 4, KILL_TWICE = 8, GRADIENT = 16 };
    static const struct {
        unsigned with, instructions;
    } forms[] = {
        {0, 3},           {KILL, 9},      {KILL_OTHER, 9},
        {KILL_TWICE, 15}, {DEPENDENT, 7}, {DEPENDENT | KILL, 13},
        {GRADIENT, 0},
    };
    for (unsigned f = 0; f < sizeof(forms) / sizeof(forms[0]); f++) {
        static struct sgx535_fs_variant v;
        struct builder b = {.n = 0};
        const unsigned with = forms[f].with;
        uint16_t at[2], out[4], texel[2][4];
        for (unsigned k = 0; k < 2; k++) {
            at[k] = add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = (uint8_t)k));
            if (with & DEPENDENT)
                at[k] = add(&b, I(.op = SGX535_FS_MAD,
                                  .src = {at[k], constf(&b, 0.5f), constf(&b, 0.125f)}));
            if (with & GRADIENT)
                at[k] =
                    op2(&b, SGX535_FS_ADD, at[k], add(&b, I(.op = SGX535_FS_DDX, .src = {at[k]})));
        }
        for (unsigned unit = 0; unit < (with & KILL_OTHER ? 2u : 1u); unit++) {
            const uint16_t tex = add(&b, I(.op = SGX535_FS_TEX, .dim = 2, .index = (uint16_t)unit,
                                           .src = {at[0], at[1]}));
            for (unsigned k = 0; k < 4; k++)
                texel[unit][k] = add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {tex}));
        }
        for (unsigned kill = 0; kill < (with & KILL_TWICE            ? 2u
                                        : with & (KILL | KILL_OTHER) ? 1u
                                                                     : 0u);
             kill++) {
            const uint16_t alpha = texel[with & KILL_OTHER ? 1 : 0][kill ? 1 : 3];
            add(&b, I(.op = SGX535_FS_KILL,
                      .src = {op2(&b, SGX535_FS_SLT, alpha, constf(&b, kill ? 0.25f : 0.5f))}));
        }
        for (unsigned k = 0; k < 4; k++)
            out[k] = op2(&b, SGX535_FS_MUL, texel[0][k],
                         add(&b, I(.op = SGX535_FS_INPUT, .comp = (uint8_t)k)));
        outputs(&b, out[0], out[1], out[2], out[3]);
        const struct sgx535_fs_key key = texenv_key(COLOUR_UNORM);
        /* with gradients a read may stage its coordinates in the colour's registers */
        if (with & GRADIENT) {
            CHECK(texenv_link(b.ir, b.n, &key, NULL, &v) == SGX535_FS_OK &&
                  body.color_form == SGX535_FS_COLOR_FLOAT);
            continue;
        }
        CHECK(texenv_link(b.ir, b.n, &key, NULL, &v) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_PACKED_WORD &&
              v.instruction_count == forms[f].instructions);
        if (dump || v.instruction_count != forms[f].instructions)
            print_variant("statements", &v);
        color_word_same_reads(&b, &key, &v);
    }
}

/* A container's texel as a byte source: beside the F32 program of the same colour, the texture unit
 * is asked for the same coordinates, LOD and gradients bit for bit and answers the same texels.
 * The colour is then the F32 program's exactly where its other sources are bytes and one SOP2
 * makes it, within one step for an F32 colour between the bytes (GL 2.1 2.14.9) and within the
 * chained forms' steps (color_word_combine). Every wrap pair and LOD form; one unit's container
 * beside a direct read, and both units'; epilogues in one and in two phases; fog. Every colour byte
 * with every texel byte for MODULATE. */
static void color_word_container(void)
{
    static const uint8_t modes[3] = {SGX535_FS_WRAP_HW, SGX535_FS_WRAP_REPEAT,
                                     SGX535_FS_WRAP_MIRRORED},
                         lods[3] = {3, 1, 0};
    static const struct {
        unsigned env, colour, containers, steps; /* CONTAINERS: a mask of units */
    } forms[] = {
        {ENV_MODULATE, COLOUR_UNORM, 1, 0},    {ENV_MODULATE, COLOUR_PACKED, 1, 0},
        {ENV_MODULATE, COLOUR_UNIFORM, 1, 0},  {ENV_REPLACE, COLOUR_UNORM, 1, 0},
        {ENV_REPLACE_RGB, COLOUR_UNORM, 1, 0}, {ENV_ADD, COLOUR_UNORM, 1, 0},
        {ENV_TEXEL2, COLOUR_UNORM, 1, 0},      {ENV_SQUARE_ALPHA, COLOUR_UNORM, 1, 0},
        {ENV_COMBINE2, COLOUR_UNORM, 1, 0},    {ENV_COMBINE4, COLOUR_FLAT, 1, 1},
        {ENV_COMBINE8, COLOUR_FLAT, 1, 2},     {ENV_LIGHTMAP, COLOUR_UNIFORM, 1, 1},
        {ENV_LIGHTMAP, COLOUR_UNIFORM, 2, 1},  {ENV_LIGHTMAP, COLOUR_UNIFORM, 3, 1},
        {ENV_THREE, COLOUR_PACKED, 1, 1},      {ENV_THREE, COLOUR_PACKED, 3, 1},
        {ENV_VMODEL, COLOUR_PACKED, 2, 1},     {ENV_VMODEL, COLOUR_PACKED, 3, 1},
    };
    static const struct sgx535_fs_feedback greater = {
        .depth_func = 7, .stencil_func = 7, .back_func = 7, .alpha_func = 4, .alpha_ref = 128};
    struct sgx535_fs_epilogue_key ends[5];
    for (unsigned i = 0; i < 5; i++)
        ends[i] =
            (struct sgx535_fs_epilogue_key){.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15};
    ends[1].blend = 1, ends[1].rgb_src = ends[1].alpha_src = SGX535_FS_SRC_ALPHA;
    ends[1].rgb_dst = ends[1].alpha_dst = SGX535_FS_ONE_MINUS_SRC_ALPHA;
    ends[2] = ends[1], ends[2].alpha_test = 1;
    ends[3].colormask = 5;
    ends[4].logic = 1, ends[4].logic_op = 6;
    unsigned seed = 5, reads = 0, between = 0;
    for (unsigned f = 0; f < sizeof(forms) / sizeof(forms[0]); f++)
        for (unsigned form = 0; form < 9u * 3u * 5u * 2u; form++) {
            static struct sgx535_fs_variant word, f32;
            struct builder b = {.n = 0}, r = {.n = 0};
            const unsigned m = form % 9u, l = form / 9u % 3u, end = form / 27u % 5u;
            const bool uniform = forms[f].colour == COLOUR_UNIFORM,
                       unorm = forms[f].colour == COLOUR_UNORM, fogged = form / 135u;
            struct sgx535_fs_key key = texenv_key(forms[f].colour);
            for (unsigned s = 0; s < 2; s++)
                if (forms[f].containers >> s & 1u) {
                    key.sampler[s].apron = SGX535_FS_APRON_CONTAINER;
                    key.sampler[s].wrap[0] = modes[m % 3u], key.sampler[s].wrap[1] = modes[m / 3u];
                    key.sampler[s].container_unit_lod = lods[l];
                }
            texenv_fog = fogged ? FOG_LINEAR : -1;
            const uint32_t n = texenv_program(&b, forms[f].env, false, true, false, uniform),
                           nr = texenv_program(&r, forms[f].env, false, true, !fogged, uniform);
            texenv_fog = -1;
            struct sgx535_fs_key reference = key;
            if (fogged) {
                key.varying[3] = reference.varying[3] =
                    (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 1, 0};
                key.unorm_fog = FOG_COLOUR + 1u;
            }
            const enum sgx535_fs_status status = texenv_link(b.ir, n, &key, &ends[end], &word);
            CHECK(status == SGX535_FS_OK && body.color_form != SGX535_FS_COLOR_FLOAT &&
                  body.fog == fogged);
            /* a temporary for each container's texel; the epilogue's own are others */
            CHECK(__builtin_popcountll(body.color_temps) ==
                  __builtin_popcount(forms[f].containers));
            if (body.color_form == SGX535_FS_COLOR_CHAINED_WORD) {
                static struct sgx535_fs_variant v;
                static struct sgx535_fs_program held;
                held = body, held.color_temps = 0xffffu;
                CHECK(word.temps < 16 && sgx535_fs_link(&held, &ends[end], &v) == SGX535_FS_OK &&
                      v.temps > 16);
            }
            CHECK(texenv_link(r.ir, nr, &reference, &ends[end], &f32) == SGX535_FS_OK &&
                  body.color_form == SGX535_FS_COLOR_FLOAT);
            CHECK(word.instruction_count < f32.instruction_count &&
                  word.pass_type == f32.pass_type);
            /* the reads under the clamped and the repeated pair of axes: FMADs, SMP and WDF, or
             * the gradients' ten before them; then an F32 colour's two packs and the SOP2 */
            if (f < 3 && !fogged && !end && !l && (m == 0 || m == 4))
                CHECK(word.instruction_count == (m ? 12u : 4u) + (unorm ? 3u : 1u));
            /* every pair of bytes under the forms PrBoom+'s walls take, a sample under others */
            const bool all = f < 3 && form < 9u && m < 2;
            for (unsigned i = 0; i < (all ? 65536u : 96u); i++) {
                struct container_reads got_reads = {0}, ref_reads = {0};
                struct texenv_quad q = {.feedback = ends[end].alpha_test ? &greater : NULL,
                                        .blend_color = rnd32(&seed)};
                float cf[16], fogc[4], cb[16] = {0};
                uint32_t got[4], ref[4];
                bool dw[4], dr[4];
                const unsigned t = all ? i & 255u : rnd32(&seed) >> 8 & 0x1fffu,
                               c = all ? i >> 8 : rnd32(&seed) >> 8 & 255u;
                const bool off = unorm && i & 1u && !all;
                for (unsigned p = 0; p < 4; p++) {
                    /* a quad from the centre, an edge or just before an edge of a texel */
                    const float in = i % 3u == 0 || all ? 0.5f : i % 3u == 1 ? 0.0f : 0.999999f;
                    q.c[p] = spread(uniform ? c : c + p, 37);
                    q.t[p] = rnd32(&seed), q.t1[p] = rnd32(&seed), q.o0[p] = rnd32(&seed);
                    got_reads.at[p][0] = ((float)(t % 96u + (p & 1u)) + in) / 96.0f;
                    got_reads.at[p][1] = ((float)(t / 96u % 80u + (p >> 1)) + in) / 80.0f;
                    if (key.sampler[0].wrap[0] | key.sampler[1].wrap[0])
                        got_reads.at[p][0] += (float)((int)(i % 5u) - 2);
                    if (key.sampler[0].wrap[1] | key.sampler[1].wrap[1])
                        got_reads.at[p][1] -= (float)(i % 4u);
                    fogc[p] = (float)(rnd32(&seed) >> 16) / 50000.0f - 0.1f;
                    for (unsigned k = 0; k < 4; k++)
                        cf[4u * p + k] = (float)(rnd32(&seed) >> 8 & 0xffffu) / 65535.0f;
                }
                for (unsigned k = 0; k < 4; k++) {
                    q.u[k] = cb[UNIFORM_BASE + k] = (float)byte_at(q.c[0], k) / 255.0f;
                    cb[FOG_COLOUR + k] = (float)(rnd32(&seed) >> 24) / 255.0f;
                }
                cb[FOG_PARAMS] = -1.25f, cb[FOG_PARAMS + 1u] = 1.125f;
                if (off)
                    q.cf = cf;
                if (fogged)
                    q.fogc = fogc, q.cb = cb;
                memcpy(ref_reads.at, got_reads.at, sizeof(ref_reads.at));
                q.container = &got_reads;
                const bool ran = texenv_run(&word, &q, got, dw);
                q.container = &ref_reads;
                if (!ran || !texenv_run(&f32, &q, ref, dr)) {
                    CHECK(false);
                    return;
                }
                CHECK(got_reads.count == (forms[f].containers == 3 ? 8u : 4u) &&
                      got_reads.count == ref_reads.count &&
                      !memcmp(got_reads.read, ref_reads.read, sizeof(ref_reads.read)));
                reads += got_reads.count;
                if (off || forms[f].steps) {
                    /* the blend adds the alpha's steps to the colour's; a test or a logic op may
                     * make any difference of one */
                    for (unsigned p = 0; (!end || (end == 1 && !fogged)) && p < 4; p++)
                        for (unsigned k = 0; k < 4; k++) {
                            const unsigned steps = off ? 1u : forms[f].steps;
                            const unsigned d =
                                (unsigned)abs((int)byte_at(got[p], k) - (int)byte_at(ref[p], k));
                            CHECK(d <= steps + (end ? steps : fogged && k < 3 ? 1u : 0u));
                            between += off && d;
                        }
                    continue;
                }
                for (unsigned p = 0; p < 4; p++) {
                    CHECK(dw[p] == dr[p]);
                    for (unsigned k = 0; !dw[p] && !(fogged && end) && k < 4; k++)
                        CHECK(abs((int)byte_at(got[p], k) - (int)byte_at(ref[p], k)) <=
                              (fogged && k < 3 ? 1 : 0));
                }
            }
        }
    CHECK(reads > 1000000u && between > 1000u);
    /* outside the forms, of a container or read directly: bytes in another order than the colour's,
     * a texel of one byte; of a container: a texel that USE decodes. Within them: a bias
     * in the shader, either coordinate not iterated */
    for (unsigned refused = 0; refused < 8; refused++) {
        static struct sgx535_fs_variant v;
        const bool taken = refused && refused < 4;
        struct builder b = {.n = 0};
        struct sgx535_fs_key key = texenv_key(COLOUR_UNORM);
        if (refused < 6) {
            key.sampler[0].apron = SGX535_FS_APRON_CONTAINER;
            key.sampler[0].container_unit_lod = 3;
        }
        const uint32_t n = texenv_program(&b, ENV_MODULATE, false, false, false, false);
        for (uint32_t i = 0; i < n; i++)
            if (b.ir[i].op == SGX535_FS_TEX && refused && refused < 3) /* one a constant */
                b.ir[b.ir[i].src[refused - 1u]] =
                    I(.op = SGX535_FS_CONST, .imm = sgx535_sim_bits(0.25f));
            else if (b.ir[i].op == SGX535_FS_TEX && refused == 3)
                b.ir[i].comp = SGX535_FS_TEX_BIAS, b.ir[i].src[2] = b.ir[i].src[0];
        if (refused == 4 || refused == 6) {
            key.sampler[0].swizzle[0] = SGX535_FS_SWIZZLE_B;
            key.sampler[0].swizzle[2] = SGX535_FS_SWIZZLE_R;
        }
        if (refused == 5 || refused == 7)
            key.sampler[0].result = SGX535_FS_RESULT_U8;
        if (!refused) {
            key.sampler[0].result = SGX535_FS_RESULT_U16X4;
            key.sampler[0].storage = SGX535_FS_RESULT_U8X4;
            key.sampler[0].decode = SGX535_FS_DECODE_ALWAYS;
        }
        CHECK(texenv_link(b.ir, n, &key, NULL, &v) == SGX535_FS_OK);
        CHECK(body.color_form == (taken ? SGX535_FS_COLOR_PACKED_WORD : SGX535_FS_COLOR_FLOAT));
        if (taken)
            color_word_same_reads(&b, &key, &v);
    }
    if (dump)
        printf("containers: %u reads the same as the F32 programs', %u channels of an F32 colour "
               "one step off\n",
               reads, between);
}

/* The alpha test keeps the one instruction in phase 1 (into pa0, which atst8 reads) and moves pa0
 * in phase 2: by value, with GREATER 128 discarding by the product's alpha, for a packed or uniform
 * colour (pcoeff, sop2, atst8 | mov) and an F32 one (pcoeff, two packs, sop2, atst8 | mov). */
static void color_word_alpha_test(void)
{
    static const struct sgx535_fs_feedback greater = {
        .depth_func = 7, .stencil_func = 7, .back_func = 7, .alpha_func = 4, .alpha_ref = 128};
    static const unsigned colours[] = {COLOUR_PACKED, COLOUR_UNORM, COLOUR_UNIFORM};
    const struct sgx535_fs_epilogue_key k = {
        .target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15, .alpha_test = 1};
    unsigned seed = 7, compared = 0, discards = 0;
    for (unsigned m = 0; m < 3; m++) {
        static struct sgx535_fs_variant v;
        struct builder b = {.n = 0};
        const uint32_t n =
            texenv_program(&b, ENV_MODULATE, false, false, false, colours[m] == COLOUR_UNIFORM);
        const struct sgx535_fs_key key = texenv_key(colours[m]);
        CHECK(texenv_link(b.ir, n, &key, &k, &v) == SGX535_FS_OK);
        if (dump)
            print_variant("modulate + alpha test", &v);
        const bool f32 = colours[m] == COLOUR_UNORM;
        CHECK(v.pass_type == 4u && v.phase2 == (f32 ? 6u : 4u) &&
              v.instruction_count == (f32 ? 7u : 5u));
        for (unsigned round = 0; round < 4096; round++) {
            struct texenv_quad q = {.feedback = &greater};
            uint32_t o0[4];
            bool discarded[4];
            for (unsigned p = 0; p < 4; p++)
                q.c[p] = rnd32(&seed), q.t[p] = rnd32(&seed), q.o0[p] = 0xdeadbeefu;
            for (unsigned p = 1; colours[m] == COLOUR_UNIFORM && p < 4; p++)
                q.c[p] = q.c[0]; /* one colour for the draw */
            for (unsigned c = 0; c < 4; c++)
                q.u[c] = (float)byte_at(q.c[0], c) / 255.0f;
            CHECK(texenv_run(&v, &q, o0, discarded));
            for (unsigned p = 0; p < 4; p++) {
                const unsigned alpha =
                    texenv_exact(ENV_MODULATE, 3, byte_at(q.c[p], 3), byte_at(q.t[p], 3));
                CHECK(discarded[p] == (alpha <= 128u));
                discards += discarded[p];
                if (discarded[p])
                    continue;
                compared++;
                for (unsigned c = 0; c < 4; c++)
                    CHECK(byte_at(o0[p], c) ==
                          texenv_exact(ENV_MODULATE, c, byte_at(q.c[p], c), byte_at(q.t[p], c)));
            }
        }
    }
    CHECK(compared > 1000 && discards > 1000);
    /* the chained form (Quake's view model, two SOP2s into pa0) discards by the second's alpha */
    {
        static struct sgx535_fs_variant v;
        struct builder b = {.n = 0};
        const uint32_t n = texenv_program(&b, ENV_VMODEL, false, true, false, false);
        const struct sgx535_fs_key key = texenv_key(COLOUR_PACKED);
        compared = discards = 0;
        CHECK(texenv_link(b.ir, n, &key, &k, &v) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_CHAINED_WORD);
        if (dump)
            print_variant("view model + alpha test", &v);
        for (unsigned round = 0; round < 4096; round++) {
            struct texenv_quad q = {.feedback = &greater};
            uint32_t o0[4];
            bool discarded[4];
            for (unsigned p = 0; p < 4; p++)
                q.c[p] = rnd32(&seed) | 0xc0000000u, q.t[p] = rnd32(&seed) | 0xc0000000u,
                q.t1[p] = rnd32(&seed) | 0x80000000u, q.o0[p] = 0xdeadbeefu;
            CHECK(texenv_run(&v, &q, o0, discarded));
            for (unsigned p = 0; p < 4; p++) {
                unsigned want[4];
                for (unsigned c = 0; c < 4; c++)
                    want[c] = combine_exact(ENV_VMODEL, c, byte_at(q.c[p], c), byte_at(q.t[p], c),
                                            byte_at(q.t1[p], c));
                CHECK(discarded[p] == (want[3] <= 128u));
                discards += discarded[p];
                for (unsigned c = 0; !discarded[p] && c < 4; c++)
                    CHECK(byte_at(o0[p], c) == want[c]);
                compared += !discarded[p];
            }
        }
        CHECK(compared > 1000 && discards > 1000);
    }
}

/* The colour forms (a texel moved, a packed or uniform colour's SOP2, an F32 colour packed and
 * then SOP2) under every other epilogue: blends (constant colour and SRC_ALPHA_SATURATE premultiplied,
 * terms rounded, separate equations), partial colour masks, logic ops, an occlusion query's kept
 * tag, the stencil erratum's punch-through (one and two faces) and an alpha test with a blend; o0
 * and the verdicts equal to the F32 program's, link refusals alike. */
static void color_word_epilogues(void)
{
    static const struct {
        unsigned env, colour;
    } forms[] = {{ENV_REPLACE, COLOUR_UNORM},    {ENV_MODULATE, COLOUR_PACKED},
                 {ENV_MODULATE, COLOUR_UNIFORM}, {ENV_MODULATE, COLOUR_UNORM},
                 {ENV_ADD, COLOUR_PACKED},       {ENV_COMBINE2, COLOUR_UNIFORM},
                 {ENV_LIGHTMAP, COLOUR_UNIFORM}};
    static const uint8_t factors[][4] = {
        {SGX535_FS_SRC_ALPHA, SGX535_FS_ONE_MINUS_SRC_ALPHA, SGX535_FS_ONE, SGX535_FS_ZERO},
        {SGX535_FS_ONE, SGX535_FS_ONE, SGX535_FS_ONE, SGX535_FS_ONE},
        {SGX535_FS_DST_COLOR, SGX535_FS_ZERO, SGX535_FS_DST_ALPHA, SGX535_FS_ZERO},
        {SGX535_FS_CONSTANT_COLOR, SGX535_FS_ONE_MINUS_CONSTANT_ALPHA, SGX535_FS_CONSTANT_ALPHA,
         SGX535_FS_ONE},
        {SGX535_FS_SRC_ALPHA_SATURATE, SGX535_FS_ONE, SGX535_FS_ONE, SGX535_FS_ONE},
        {SGX535_FS_SRC_COLOR, SGX535_FS_ONE_MINUS_DST_COLOR, SGX535_FS_SRC_ALPHA,
         SGX535_FS_ONE_MINUS_DST_ALPHA},
    };
    static const uint8_t equations[][2] = {{SGX535_FS_EQ_ADD, SGX535_FS_EQ_ADD},
                                           {SGX535_FS_EQ_REVERSE_SUBTRACT, SGX535_FS_EQ_ADD},
                                           {SGX535_FS_EQ_SUBTRACT, SGX535_FS_EQ_MAX},
                                           {SGX535_FS_EQ_MIN, SGX535_FS_EQ_SUBTRACT}};
    struct sgx535_fs_epilogue_key keys[192];
    unsigned count = 0, seed = 11, linked = 0, refused = 0;
    for (unsigned target = 0; target < 2; target++) {
        const struct sgx535_fs_epilogue_key base = {.target = (uint8_t)target, .colormask = 15};
        keys[count++] = base;
        for (unsigned f = 0; f < sizeof(factors) / sizeof(factors[0]); f++)
            for (unsigned q = 0; q < sizeof(equations) / sizeof(equations[0]); q++)
                for (unsigned rounding = 0; rounding < 2; rounding++) {
                    struct sgx535_fs_epilogue_key k = base;
                    k.blend = 1, k.rgb_src = factors[f][0], k.rgb_dst = factors[f][1];
                    k.alpha_src = factors[f][2], k.alpha_dst = factors[f][3];
                    k.rgb_eq = equations[q][0], k.alpha_eq = equations[q][1];
                    k.rounding = (uint8_t)rounding;
                    keys[count++] = k;
                    if (q == 0 && rounding == 0) { /* with a mask, and with an alpha test */
                        k.colormask = 5, keys[count++] = k;
                        k.colormask = 15, k.alpha_test = 1, keys[count++] = k;
                    }
                }
        for (unsigned mask = 1; mask < 15; mask += 3) {
            struct sgx535_fs_epilogue_key k = base;
            k.colormask = (uint8_t)mask;
            keys[count++] = k;
        }
        for (unsigned op = 0; op < 16; op++) {
            struct sgx535_fs_epilogue_key k = base;
            k.logic = 1, k.logic_op = (uint8_t)op;
            keys[count++] = k;
            if (op == 7) /* OR with a mask */
                k.colormask = 6, keys[count++] = k;
        }
        {
            struct sgx535_fs_epilogue_key k = base;
            k.colormask = 0, k.keep_tag = 1, keys[count++] = k;
            k = base, k.stencil_pt = 1, keys[count++] = k;
            k.two_face = 1, keys[count++] = k;
            k = base, k.stencil_pt = 1, k.colormask = 9, keys[count++] = k;
        }
    }
    CHECK(count <= sizeof(keys) / sizeof(keys[0]));
    for (unsigned f = 0; f < sizeof(forms) / sizeof(forms[0]); f++)
        for (unsigned i = 0; i < count; i++) {
            static struct sgx535_fs_variant word, f32;
            struct builder b = {.n = 0}, r = {.n = 0};
            const uint32_t n = texenv_program(&b, forms[f].env, false, false, false,
                                              forms[f].colour == COLOUR_UNIFORM),
                           nr = texenv_program(&r, forms[f].env, false, false, true,
                                               forms[f].colour == COLOUR_UNIFORM);
            const struct sgx535_fs_key key = texenv_key(forms[f].colour);
            const enum sgx535_fs_status sw = texenv_link(b.ir, n, &key, &keys[i], &word);
            const uint8_t form = body.color_form;
            const enum sgx535_fs_status sr = texenv_link(r.ir, nr, &key, &keys[i], &f32);
            CHECK(form != SGX535_FS_COLOR_FLOAT && sw == sr);
            if (sw != SGX535_FS_OK) {
                refused++;
                continue;
            }
            linked++;
            CHECK(word.pass_type == f32.pass_type && !!word.phase2 == !!f32.phase2 &&
                  word.no_color == f32.no_color);
            if (!word.instruction_count || !f32.instruction_count) { /* NOOP: nothing runs */
                CHECK(word.instruction_count == f32.instruction_count);
                continue;
            }
            for (unsigned round = 0; round < 64; round++) {
                struct texenv_quad q = {.blend_color = rnd32(&seed)};
                uint32_t got[4], ref[4];
                bool dw[4], dr[4];
                for (unsigned p = 0; p < 4; p++) {
                    q.c[p] = rnd32(&seed);
                    q.t[p] = rnd32(&seed);
                    q.t1[p] = forms[f].env == ENV_LIGHTMAP ? rnd32(&seed) : 0u;
                    q.o0[p] = rnd32(&seed);
                    q.back[p] = (unsigned)(rnd(&seed) & 1);
                }
                for (unsigned k = 0; k < 4; k++)
                    q.u[k] = (float)byte_at(q.c[0], k) / 255.0f;
                if (!texenv_run(&word, &q, got, dw) || !texenv_run(&f32, &q, ref, dr)) {
                    CHECK(false);
                    return;
                }
                for (unsigned p = 0; p < 4; p++)
                    CHECK(dw[p] == dr[p] && (dw[p] || got[p] == ref[p]));
            }
        }
    CHECK(linked > 7u * 100u);
    if (dump)
        printf("colour forms x %u epilogue keys: %u linked, %u refused alike\n", count, linked,
               refused);
}

/* Scene loads and copies (poulsback_fragment_create_load, util_blitter's colour fetch: a direct
 * read's channels as COLOR0) become one `mov o0, pa0` where the read has no swizzle: every byte
 * in every channel, each channel's distinct, written as the F32 program (unpack, pack) wrote it
 * and as the texel holds it, under the targets and masks a load or blit links; a swizzle keeps
 * the F32 program. */
static void color_word_scene_load(void)
{
    static const uint8_t swizzles[][4] = {
        {0, 0, 0, 0},
        {SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_G, SGX535_FS_SWIZZLE_B, SGX535_FS_SWIZZLE_A},
        {0, 0, 0, SGX535_FS_SWIZZLE_ONE}, /* BGRX8 */
        {SGX535_FS_SWIZZLE_B, SGX535_FS_SWIZZLE_G, SGX535_FS_SWIZZLE_R, SGX535_FS_SWIZZLE_A},
    };
    static const struct sgx535_fs_epilogue_key keys[] = {
        {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15},
        {.target = SGX535_FS_TARGET_RGB8, .colormask = 15},
        {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 7},
        {.target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 8},
    };
    for (unsigned s = 0; s < sizeof(swizzles) / sizeof(swizzles[0]); s++)
        for (unsigned k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
            static struct sgx535_fs_variant word, f32;
            struct builder b = {.n = 0}, r = {.n = 0};
            struct sgx535_fs_key key = {0};
            uint16_t tex, c[4];
            key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
            memcpy(key.sampler[0].swizzle, swizzles[s], 4);
            for (unsigned x = 0; x < 2; x++) {
                struct builder *y = x ? &r : &b;
                const uint16_t one = constf(y, 1.0f);
                tex = add(y, I(.op = SGX535_FS_TEX, .dim = 2,
                               .src = {add(y, I(.op = SGX535_FS_INPUT, .comp = 0)),
                                       add(y, I(.op = SGX535_FS_INPUT, .comp = 1))}));
                for (unsigned i = 0; i < 4; i++) {
                    c[i] = add(y, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)i, .src = {tex}));
                    if (x)
                        c[i] = op2(y, SGX535_FS_MUL, c[i], one);
                }
                outputs(y, c[0], c[1], c[2], c[3]);
            }
            CHECK(texenv_link(b.ir, b.n, &key, &keys[k], &word) == SGX535_FS_OK);
            CHECK(body.color_form == (s < 2 ? SGX535_FS_COLOR_WORD : SGX535_FS_COLOR_FLOAT));
            CHECK(texenv_link(r.ir, r.n, &key, &keys[k], &f32) == SGX535_FS_OK &&
                  body.color_form == SGX535_FS_COLOR_FLOAT);
            CHECK(s >= 2 || keys[k].colormask != 15 || word.instruction_count == 1u);
            for (unsigned v = 0; v < 256; v++)
                for (unsigned step = 1; step < 256; step += 50) {
                    struct texenv_quad q = {.blend_color = 0};
                    uint32_t got[4], ref[4];
                    for (unsigned p = 0; p < 4; p++)
                        q.t[p] = spread(v + 64u * p, step), q.o0[p] = spread(255u - v, 29);
                    CHECK(texenv_run(&word, &q, got, NULL) && texenv_run(&f32, &q, ref, NULL));
                    for (unsigned p = 0; p < 4; p++) {
                        CHECK(got[p] == ref[p]);
                        if (s < 2 && keys[k].colormask == 15 && keys[k].target == 0)
                            CHECK(got[p] == q.t[p]);
                    }
                }
        }
}

/* The int (KIND 1) or bool (2) uniform of DWORD, from an SA word or from the draw's COPY. */
static uint16_t integer(struct builder *b, bool copy, uint16_t dword, uint8_t kind)
{
    if (!copy)
        return add(b, I(.op = SGX535_FS_UNIFORM, .index = dword, .comp = kind));
    const uint16_t quad =
        add(b, I(.op = SGX535_FS_FETCH, .comp = 1, .index = (uint16_t)(dword & ~3u)));
    return add(b, I(.op = SGX535_FS_FETCHC, .comp = dword & 3u, .imm = kind, .index = dword,
                    .src = {quad}));
}
/* sgx535_fs_fold_candidates on QuakeSpasm's world program as the adapter gives it: a select on a
 * bool before the discard, whose guard (a bool times alpha < 0.666) still comes first; a branch on
 * a bool; exp2(-d d z z log2 e) fog on a float; the floor of an int; then four more guards, the
 * last past the eight. A uniform read only as an output, a texture coordinate or a varying-only condition is no
 * candidate, and a dword read twice counts once. COPY: the ints and bools lie in the draw's copy. */
static void fold_candidates(bool copy)
{
    struct builder b = {.n = 0};
    struct sgx535_fs_fold f[SGX535_FS_FOLDS];
    const uint16_t s = add(&b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0)),
                   t = add(&b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1)),
                   z = add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0)),
                   bias = add(&b, I(.op = SGX535_FS_UNIFORM, .index = 9));
    const uint16_t tex =
        add(&b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {op2(&b, SGX535_FS_ADD, s, bias), t}));
    const uint16_t alpha = add(&b, I(.op = SGX535_FS_TEXC, .comp = 3, .src = {tex}));
    const uint16_t red = add(&b, I(.op = SGX535_FS_TEXC, .comp = 0, .src = {tex}));
    const uint16_t over = integer(&b, copy, 1, 2);
    const uint16_t lit =
        add(&b, I(.op = SGX535_FS_SEL, .src = {over, op2(&b, SGX535_FS_ADD, red, red), red}));
    const uint16_t test = integer(&b, copy, 2, 2);
    add(&b,
        I(.op = SGX535_FS_KILL, .src = {op2(&b, SGX535_FS_MUL, test,
                                            op2(&b, SGX535_FS_SLT, alpha, constf(&b, 0.666f)))}));
    /* a per-pixel condition alone */
    add(&b, I(.op = SGX535_FS_SEL, .src = {op2(&b, SGX535_FS_SLT, z, s), red, alpha}));
    add(&b, I(.op = SGX535_FS_IF,
              .src = {op2(&b, SGX535_FS_SNE, integer(&b, copy, 0, 2), constf(&b, 0.0f))}));
    add(&b, I(.op = SGX535_FS_ENDIF));
    const uint16_t d = add(&b, I(.op = SGX535_FS_UNIFORM, .index = 4));
    uint16_t e = op2(&b, SGX535_FS_MUL, op2(&b, SGX535_FS_MUL, d, d), op2(&b, SGX535_FS_MUL, z, z));
    e = op1(&b, SGX535_FS_EXP2, op2(&b, SGX535_FS_MUL, e, constf(&b, -1.442695f)));
    /* the same bool again, and a fifth dword (an int) past the four */
    add(&b, I(.op = SGX535_FS_SEL, .src = {over, e, red}));
    add(&b, I(.op = SGX535_FS_SEL,
              .src = {add(&b, I(.op = SGX535_FS_FRACT, .src = {integer(&b, copy, 6, 1)}, .imm = 1)),
                      e, red}));
    for (uint16_t k = 10; k < 14; k++)
        add(&b, I(.op = SGX535_FS_SEL, .src = {integer(&b, copy, k, 2), e, red}));
    outputs(&b, lit, e, red, add(&b, I(.op = SGX535_FS_UNIFORM, .index = 3)));
    CHECK(sgx535_fs_fold_candidates(b.ir, b.n, f) == 8u);
    CHECK(f[0].dword == 2 && f[0].kind == 2 && f[1].dword == 1 && f[1].kind == 2);
    CHECK(f[2].dword == 0 && f[2].kind == 2 && f[3].dword == 4 && f[3].kind == 0);
    CHECK(f[4].dword == 6 && f[4].kind == 1 && f[5].dword == 10 && f[7].dword == 12 &&
          f[7].kind == 2);
    /* without the discard and the selects on the first bool: the last guard is in */
    for (uint32_t i = 0; i < b.n; i++)
        if (b.ir[i].op == SGX535_FS_KILL || (b.ir[i].op == SGX535_FS_SEL && b.ir[i].src[0] == over))
            b.ir[i].op = SGX535_FS_MOV;
    CHECK(sgx535_fs_fold_candidates(b.ir, b.n, f) == 7u);
    CHECK(f[0].dword == 0 && f[1].dword == 4 && f[2].dword == 6 && f[2].kind == 1 &&
          f[6].dword == 13);
    CHECK(sgx535_fs_fold_candidates(b.ir, 0, f) == 0u &&
          sgx535_fs_fold_candidates(NULL, b.n, f) == 0u);
    /* eight ANDs, z < limit && 1 <= count and z < limit && flag, as selects: count and the flag
     * come before the limits, which fill the rest */
    b.n = 0;
    const uint16_t depth = add(&b, I(.op = SGX535_FS_INPUT)), none = constf(&b, 0.0f),
                   count = integer(&b, copy, 40, 1), flag = integer(&b, copy, 41, 2);
    for (uint16_t k = 0; k < 8; k++) {
        const uint16_t below = op2(&b, SGX535_FS_SLT, depth,
                                   add(&b, I(.op = SGX535_FS_UNIFORM, .index = k))),
                       on = k ? op2(&b, SGX535_FS_SGE, count, constf(&b, (float)k)) : flag;
        add(&b, I(.op = SGX535_FS_SEL, .src = {below, on, none}));
    }
    CHECK(sgx535_fs_fold_candidates(b.ir, b.n, f) == 8u);
    CHECK(f[0].dword == 41 && f[0].kind == 2 && f[1].dword == 0 && f[2].dword == 40 &&
          f[2].kind == 1 && f[3].dword == 1 && f[7].dword == 5);
    /* a table of nine flags read at an integer, as selects: the index alone, as one value of it
     * leaves one flag */
    b.n = 0;
    const uint16_t at = integer(&b, copy, 50, 1);
    uint16_t entry = integer(&b, copy, 59, 2);
    for (uint16_t k = 0; k < 8; k++) {
        const uint16_t here = op2(&b, SGX535_FS_SEQ, at, constf(&b, (float)k)),
                       own = integer(&b, copy, (uint16_t)(51 + k), 2);
        entry = add(&b, I(.op = SGX535_FS_SEL, .src = {here, own, entry}));
    }
    outputs(&b, entry, entry, entry, entry);
    CHECK(sgx535_fs_fold_candidates(b.ir, b.n, f) == 1u && f[0].dword == 50 && f[0].kind == 1);
}

/* The candidates an indexed read's fetch adds: the integer its index is computed from, where the
 * program takes a quad's derivatives or the fetch is LOOPED, a table's beside a loop (FETCH index 1),
 * whether or not that still stands; also where the index is a floor (LEAF FRACT) or doubled twelve
 * times (ADD). None for an index that a varying or a float is part of. GUARDS selects on bools come
 * before it. */
static uint32_t fetch_folds(uint32_t beside, bool looped, uint32_t leaf, unsigned guards,
                            struct sgx535_fs_fold f[SGX535_FS_FOLDS])
{
    struct builder b = {.n = 0};
    const uint16_t v = add(&b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
    uint16_t at = add(&b, I(.op = SGX535_FS_UNIFORM, .index = 20, .comp = 1)), x = v;
    if (leaf == SGX535_FS_INPUT)
        at = op2(&b, SGX535_FS_ADD, at, v);
    else if (leaf == SGX535_FS_UNIFORM)
        at = op2(&b, SGX535_FS_ADD, at, add(&b, I(.op = SGX535_FS_UNIFORM, .index = 21)));
    else if (leaf == SGX535_FS_FRACT)
        at = add(&b, I(.op = SGX535_FS_MOV,
                       .src = {add(&b, I(.op = SGX535_FS_FRACT, .src = {at}, .imm = 1))},
                       .mod = {SGX535_USE_NEG}));
    for (unsigned k = 0; leaf == SGX535_FS_ADD && k < 12u; k++)
        at = op2(&b, SGX535_FS_ADD, at, at);
    at = op2(&b, SGX535_FS_MAX, op2(&b, SGX535_FS_MIN, at, constf(&b, 7.0f)), constf(&b, 0.0f));
    at = add(&b, I(.op = SGX535_FS_FETCH, .index = looped, .src = {at}));
    x = op2(&b, SGX535_FS_MUL, x, add(&b, I(.op = SGX535_FS_FETCHC, .src = {at})));
    if (beside == SGX535_FS_LOOP) {
        add(&b, I(.op = SGX535_FS_LOOP));
        add(&b, I(.op = SGX535_FS_BREAK));
        add(&b, I(.op = SGX535_FS_ENDLOOP));
    } else if (beside == SGX535_FS_DDX) {
        x = op2(&b, SGX535_FS_ADD, x, op1(&b, SGX535_FS_DDX, v));
    } else if (beside) { /* TEX, of the LOD form BESIDE >> 8 */
        const uint16_t t = add(
            &b, I(.op = SGX535_FS_TEX, .dim = 2, .comp = (uint8_t)(beside >> 8), .src = {v, v, v}));
        x = op2(&b, SGX535_FS_ADD, x, add(&b, I(.op = SGX535_FS_TEXC, .src = {t})));
    }
    for (unsigned k = 0; k < guards; k++)
        x = add(&b, I(.op = SGX535_FS_SEL,
                      .src = {add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)k, .comp = 2)),
                              x, v}));
    outputs(&b, x, x, x, x);
    return sgx535_fs_fold_candidates(b.ir, b.n, f);
}
static void fold_fetches(void)
{
    enum {
        IMPLICIT = SGX535_FS_TEX | SGX535_FS_TEX_IMPLICIT << 8,
        BIAS = SGX535_FS_TEX | SGX535_FS_TEX_BIAS << 8,
        LOD = SGX535_FS_TEX | SGX535_FS_TEX_LOD << 8
    };
    static const struct {
        uint32_t beside;
        bool quad;
    } cases[] = {{0, false},       {LOD, false}, {SGX535_FS_LOOP, false},
                 {IMPLICIT, true}, {BIAS, true}, {SGX535_FS_DDX, true}};
    struct sgx535_fs_fold f[SGX535_FS_FOLDS];
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++)
        for (unsigned looped = 0; looped < 2u; looped++) {
            const uint32_t n = fetch_folds(cases[c].beside, looped, 0, 0, f);
            CHECK(n == (looped || cases[c].quad));
            CHECK(!n || (f[0].dword == 20 && f[0].kind == 1));
            CHECK(fetch_folds(cases[c].beside, looped, SGX535_FS_FRACT, 0, f) == n);
            CHECK(fetch_folds(cases[c].beside, looped, SGX535_FS_ADD, 0, f) == n);
            CHECK(!fetch_folds(cases[c].beside, looped, SGX535_FS_INPUT, 0, f));
            CHECK(!fetch_folds(cases[c].beside, looped, SGX535_FS_UNIFORM, 0, f));
        }
    /* the selects keep their places, the last one too */
    for (unsigned guards = 7; guards <= 8u; guards++) {
        CHECK(fetch_folds(SGX535_FS_DDX, true, 0, guards, f) == 8u);
        for (unsigned k = 0; k < guards; k++)
            CHECK(f[k].dword == k && f[k].kind == 2);
        CHECK(guards == 8u || (f[7].dword == 20 && f[7].kind == 1));
    }
}

/* COLOR0's alpha provably 1.0 (sgx535_fs_alpha_one, the alpha test the draw drops): which programs
 * it takes and the texel channels and uniforms it names, and what it refuses. */
enum alpha_case {
    ALPHA_CONST,
    ALPHA_TEXEL,
    ALPHA_MODULATE,
    ALPHA_SATURATED,
    ALPHA_SELECT,
    ALPHA_ABS,
    ALPHA_DEPTH,
    ALPHA_VARYING_LOOP, /* the last it takes */
    ALPHA_NEG_OUTPUT,
    ALPHA_NEG_MOV,
    ALPHA_IN_IF,
    ALPHA_TWICE,
    ALPHA_TIMES_TWO,
    ALPHA_MAX_HALF,
    ALPHA_ADD,
    ALPHA_VARYING,
    ALPHA_INT_UNIFORM,
    ALPHA_NONE,
    ALPHA_FIVE_TEXELS,
    ALPHA_CASES
};
static uint32_t alpha_program(struct builder *b, enum alpha_case c)
{
    const uint16_t s = add(b, I(.op = SGX535_FS_INPUT, .comp = 0)),
                   t = add(b, I(.op = SGX535_FS_INPUT, .comp = 1)), one = constf(b, 1.0f);
    uint16_t texel[5], alpha = one;
    for (uint16_t u = 0; u < 5; u++)
        texel[u] = add(b, I(.op = SGX535_FS_TEXC, .comp = 3,
                            .src = {add(b, I(.op = SGX535_FS_TEX, .index = (uint16_t)(2u + u),
                                             .dim = 2, .src = {s, t}))}));
    const uint16_t uniform = add(b, I(.op = SGX535_FS_UNIFORM, .index = 7));
    switch (c) {
    case ALPHA_TEXEL:
        alpha = texel[0];
        break;
    case ALPHA_MODULATE:
        alpha = op2(b, SGX535_FS_MUL, texel[0], uniform);
        break;
    case ALPHA_SATURATED:
        alpha = op2(b, SGX535_FS_MIN, op2(b, SGX535_FS_MAX, uniform, constf(b, 0.0f)), one);
        break;
    case ALPHA_SELECT:
        alpha = add(b, I(.op = SGX535_FS_SEL, .src = {s, one, texel[0]}));
        break;
    case ALPHA_ABS:
        alpha = add(b, I(.op = SGX535_FS_MOV, .mod = {SGX535_USE_ABS}, .src = {texel[0]}));
        break;
    case ALPHA_NEG_MOV:
        alpha = add(b, I(.op = SGX535_FS_MOV, .mod = {SGX535_USE_NEG}, .src = {one}));
        break;
    case ALPHA_TIMES_TWO:
        alpha = op2(b, SGX535_FS_MUL, constf(b, 2.0f), texel[0]);
        break;
    case ALPHA_MAX_HALF:
        alpha = op2(b, SGX535_FS_MAX, texel[0], constf(b, 0.5f));
        break;
    case ALPHA_ADD:
        alpha = op2(b, SGX535_FS_ADD, constf(b, 0.5f), constf(b, 0.5f));
        break;
    case ALPHA_VARYING:
        alpha = add(b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 3));
        break;
    case ALPHA_INT_UNIFORM:
        alpha = add(b, I(.op = SGX535_FS_UNIFORM, .index = 8, .comp = 1));
        break;
    case ALPHA_FIVE_TEXELS:
        alpha = texel[0];
        for (unsigned u = 1; u < 5; u++)
            alpha = op2(b, SGX535_FS_MUL, alpha, texel[u]);
        break;
    default:
        break;
    }
    if (c == ALPHA_IN_IF)
        add(b, I(.op = SGX535_FS_IF, .src = {s}));
    if (c == ALPHA_VARYING_LOOP) {
        add(b, I(.op = SGX535_FS_LOOP, .imm = 1));
        add(b, I(.op = SGX535_FS_BREAK));
        add(b, I(.op = SGX535_FS_ENDLOOP));
    }
    for (uint16_t k = 0; k < 3; k++)
        add(b, I(.op = SGX535_FS_OUTPUT, .index = k, .src = {s}));
    if (c != ALPHA_NONE)
        add(b, I(.op = SGX535_FS_OUTPUT, .index = SGX535_FS_COLOR_A,
                 .mod = {c == ALPHA_NEG_OUTPUT ? SGX535_USE_NEG : 0}, .src = {alpha}));
    if (c == ALPHA_IN_IF)
        add(b, I(.op = SGX535_FS_ENDIF));
    if (c == ALPHA_TWICE)
        add(b, I(.op = SGX535_FS_OUTPUT, .index = SGX535_FS_COLOR_A, .src = {one}));
    if (c == ALPHA_DEPTH)
        add(b, I(.op = SGX535_FS_OUTPUT, .index = SGX535_FS_DEPTH, .src = {t}));
    return b->n;
}
static void alpha_one_leaves(void)
{
    static struct builder b;
    for (unsigned c = 0; c < ALPHA_CASES; c++) {
        struct sgx535_fs_alpha_one one;
        b.n = 0;
        const uint32_t n = alpha_program(&b, (enum alpha_case)c);
        const bool proved = sgx535_fs_alpha_one(b.ir, n, &one);
        const bool texel = c == ALPHA_TEXEL || c == ALPHA_MODULATE || c == ALPHA_SELECT ||
                           c == ALPHA_ABS,
                   uniform = c == ALPHA_MODULATE || c == ALPHA_SATURATED;
        if (proved != (c <= ALPHA_VARYING_LOOP))
            fprintf(stderr, "alpha one: case %u %s\n", c, proved ? "proved" : "not proved");
        CHECK(proved == (c <= ALPHA_VARYING_LOOP));
        if (!proved)
            continue;
        CHECK(one.texels == (texel ? 1u : 0u) && one.uniforms == (uniform ? 1u : 0u));
        CHECK(!texel || (one.unit[0] == 2u && one.comp[0] == 3u));
        CHECK(!uniform || one.dword[0] == 7u);
    }
    struct sgx535_fs_alpha_one none;
    CHECK(!sgx535_fs_alpha_one(NULL, 0, &none) && !none.texels && !none.uniforms);
}

/* SRC's N instructions into DST, each ADD of a MUL and a source one MAD (Mesa's late fusion of
 * a product only added, fs_nir.c); the number fused. */
static unsigned fuse_adds(struct builder *dst, const struct builder *src, uint32_t n)
{
    unsigned mads = 0;
    *dst = *src;
    for (uint32_t i = 0; i < n; i++) {
        struct sgx535_fs_instruction *in = &dst->ir[i];
        const struct sgx535_fs_instruction *m = &src->ir[in->src[0]];
        if (in->op == SGX535_FS_ADD && m->op == SGX535_FS_MUL) {
            *in = (struct sgx535_fs_instruction){.op = SGX535_FS_MAD,
                                                 .src = {m->src[0], m->src[1], in->src[1]}};
            mads++;
        }
    }
    return mads;
}

/* The uniform colour (Mesa's current attribute: glColor before glBegin, no colour array): which
 * dword sgx535_fs_color_uniform names, a constant colour alone as one `mov o0, sa`, and the F32
 * program for a key that does not vouch for it or names other dwords, or a swizzled uniform. */
static void color_word_uniform(void)
{
    static struct sgx535_fs_variant v;
    struct builder b = {.n = 0};
    uint32_t n = texenv_program(&b, ENV_MODULATE, false, false, false, true);
    struct sgx535_fs_key k = texenv_key(COLOUR_UNIFORM);
    uint8_t channels;
    CHECK(sgx535_fs_color_uniform(b.ir, n, &channels, NULL) == (int32_t)UNIFORM_BASE &&
          channels == 15u);
    k.unorm_uniform = UNIFORM_BASE + 2u;
    CHECK(texenv_link(b.ir, n, &k, NULL, &v) == SGX535_FS_OK &&
          body.color_form == SGX535_FS_COLOR_FLOAT);
    b.n = 0;
    n = texenv_program(&b, ENV_MODULATE, false, false, false, false);
    CHECK(sgx535_fs_color_uniform(b.ir, n, &channels, NULL) == -1 && !channels);
    b.n = 0;
    n = texenv_program(&b, ENV_REPLACE, false, false, false, true);
    CHECK(sgx535_fs_color_uniform(b.ir, n, &channels, NULL) == -1 && !channels);
    /* a constant colour alone */
    for (unsigned vouched = 0; vouched < 2; vouched++) {
        uint16_t c[4];
        b.n = 0;
        for (unsigned i = 0; i < 4; i++)
            c[i] = add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(UNIFORM_BASE + i)));
        outputs(&b, c[0], c[1], c[2], c[3]);
        CHECK(sgx535_fs_color_uniform(b.ir, b.n, &channels, NULL) == (int32_t)UNIFORM_BASE &&
              channels == 15u);
        k = texenv_key(COLOUR_UNIFORM);
        k.unorm_uniform = (uint16_t)(vouched ? UNIFORM_BASE + 1u : 0u);
        CHECK(texenv_link(b.ir, b.n, &k, NULL, &v) == SGX535_FS_OK);
        CHECK(body.color_form == (vouched ? SGX535_FS_COLOR_WORD : SGX535_FS_COLOR_FLOAT));
        CHECK(!vouched || v.instruction_count == 1u);
        for (unsigned x = 0; x < 256; x++) {
            struct texenv_quad q = {.blend_color = 0};
            uint32_t o0[4];
            for (unsigned i = 0; i < 4; i++)
                q.u[i] = (float)((x + 77u * i) & 255u) / 255.0f;
            CHECK(texenv_run(&v, &q, o0, NULL));
            for (unsigned i = 0; i < 4; i++)
                CHECK(byte_at(o0[0], i) == ((x + 77u * i) & 255u));
        }
    }
    /* The channels the draw checks are the ones a byte source may read. The wide world's
     * shape reads the alpha's alone; under two clamps (sat(sat(texel x uniform))) R, G and B read
     * theirs too; a key whose mask leaves out a read channel compiles F32 */
    {
        b.n = 0;
        n = texenv_program(&b, ENV_WIDE, false, true, false, true);
        CHECK(sgx535_fs_color_uniform(b.ir, n, &channels, NULL) == (int32_t)UNIFORM_BASE &&
              channels == 8u);
        k = texenv_key(COLOUR_UNIFORM);
        k.unorm_channels = 8u;
        CHECK(texenv_link(b.ir, n, &k, NULL, &v) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_CHAINED_WORD);
        uint16_t c[4];
        b.n = 0;
        const uint16_t x =
            add(&b, I(.op = SGX535_FS_TEX, .dim = 2,
                      .src = {add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0)),
                              add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1))}));
        const uint16_t zero = constf(&b, 0.0f), one = constf(&b, 1.0f);
        for (unsigned i = 0; i < 4; i++) {
            const uint16_t u =
                add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(UNIFORM_BASE + i)));
            c[i] = u;
            for (unsigned twice = 0; i < 3 && twice < 2; twice++)
                c[i] = op2(&b, SGX535_FS_MIN,
                           op2(&b, SGX535_FS_MAX,
                               twice ? c[i]
                                     : op2(&b, SGX535_FS_MUL,
                                           add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)i,
                                                     .src = {x})),
                                           u),
                               zero),
                           one);
        }
        outputs(&b, c[0], c[1], c[2], c[3]);
        CHECK(sgx535_fs_color_uniform(b.ir, b.n, &channels, NULL) == (int32_t)UNIFORM_BASE &&
              channels == 15u);
        k = texenv_key(COLOUR_UNIFORM);
        CHECK(texenv_link(b.ir, b.n, &k, NULL, &v) == SGX535_FS_OK &&
              body.color_form != SGX535_FS_COLOR_FLOAT);
        k.unorm_channels = 8u;
        CHECK(texenv_link(b.ir, b.n, &k, NULL, &v) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_FLOAT);
    }
    /* the uniform's channels out of order */
    {
        uint16_t c[4];
        b.n = 0;
        const uint16_t x =
            add(&b, I(.op = SGX535_FS_TEX, .dim = 2,
                      .src = {add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0)),
                              add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1))}));
        for (unsigned i = 0; i < 4; i++)
            c[i] = op2(
                &b, SGX535_FS_MUL, add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)i, .src = {x})),
                add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(UNIFORM_BASE + (i ^ 1u)))));
        outputs(&b, c[0], c[1], c[2], c[3]);
        CHECK(sgx535_fs_color_uniform(b.ir, b.n, &channels, NULL) == -1);
        k = texenv_key(COLOUR_UNIFORM);
        CHECK(texenv_link(b.ir, b.n, &k, NULL, &v) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_FLOAT);
    }
    /* a product plus the uniform (the wide lightmap plus the uniform colour) and the same sum
     * as Mesa's late fusion leaves it, one MAD per channel: the same dword, channels and words */
    {
        static struct builder fused;
        static struct sgx535_fs_variant sum;
        b.n = 0;
        n = texenv_program(&b, ENV_WIDE_ADD, false, true, false, true);
        CHECK(sgx535_fs_color_uniform(b.ir, n, &channels, NULL) == (int32_t)UNIFORM_BASE &&
              channels == 15u);
        k = texenv_key(COLOUR_UNIFORM);
        CHECK(texenv_link(b.ir, n, &k, NULL, &sum) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_CHAINED_WORD);
        CHECK(fuse_adds(&fused, &b, n) == 3u);
        CHECK(sgx535_fs_color_uniform(fused.ir, n, &channels, NULL) == (int32_t)UNIFORM_BASE &&
              channels == 15u);
        CHECK(texenv_link(fused.ir, n, &k, NULL, &v) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_CHAINED_WORD &&
              v.instruction_count == sum.instruction_count &&
              !memcmp(v.words, sum.words, 8u * sum.instruction_count));
    }
}

/* A scalar uniform every channel reads (a compositor's global alpha: wlroots' texel x alpha over
 * an RGBA texture, and vec4(texel.rgb, 1.0) x alpha, whose alpha is the uniform alone): no vec4
 * fits, so sgx535_fs_color_uniform names its one dword with SGX535_FS_UNIFORM_SCALAR, and under
 * that key the colour is one SOP2 reading the byte four times (SGX535_FS_CONSTANT_UNIFORM_U8X1),
 * pixel for pixel the F32 program's over every alpha byte and texel byte; a key without the flag
 * reads the vec4's dwords and keeps the F32 program. Off the byte grid the packed byte is
 * float_to_ubyte's, within one step of the F32 product. */
static void color_word_scalar_uniform(void)
{
    static const unsigned steps[4] = {51, 101, 1, 255};
    /* the scalar at dwords 0-2 too (a shader's first uniform: no vec4 has its channels there) */
    for (unsigned at = 0; at < 4; at++) {
        struct builder b = {.n = 0};
        const uint16_t x =
            add(&b, I(.op = SGX535_FS_TEX, .dim = 2,
                      .src = {add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0)),
                              add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1))}));
        const uint16_t alpha = add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)at));
        uint16_t c[4];
        for (unsigned k = 0; k < 4; k++)
            c[k] = op2(&b, SGX535_FS_MUL,
                       add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {x})), alpha);
        outputs(&b, c[0], c[1], c[2], c[3]);
        uint8_t channels;
        CHECK(sgx535_fs_color_uniform(b.ir, b.n, &channels, NULL) == (int32_t)at &&
              channels == (15u | SGX535_FS_UNIFORM_SCALAR));
    }
    for (unsigned rgbx = 0; rgbx < 2; rgbx++) {
        static struct sgx535_fs_variant word, f32;
        struct builder b = {.n = 0};
        const uint16_t x =
            add(&b, I(.op = SGX535_FS_TEX, .dim = 2,
                      .src = {add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0)),
                              add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1))}));
        const uint16_t alpha = add(&b, I(.op = SGX535_FS_UNIFORM, .index = UNIFORM_BASE));
        uint16_t c[4];
        for (unsigned k = 0; k < 4; k++)
            c[k] =
                rgbx && k == 3
                    ? alpha
                    : op2(&b, SGX535_FS_MUL,
                          add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)k, .src = {x})), alpha);
        outputs(&b, c[0], c[1], c[2], c[3]);
        uint8_t channels;
        CHECK(sgx535_fs_color_uniform(b.ir, b.n, &channels, NULL) == (int32_t)UNIFORM_BASE &&
              channels == (15u | SGX535_FS_UNIFORM_SCALAR));
        struct sgx535_fs_key k = texenv_key(COLOUR_UNIFORM);
        CHECK(texenv_link(b.ir, b.n, &k, NULL, &f32) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_FLOAT);
        k.unorm_channels = channels;
        CHECK(texenv_link(b.ir, b.n, &k, NULL, &word) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_WORD && word.instruction_count == 1u);
        unsigned u8x1 = 0;
        for (uint32_t i = 0; i < word.constant_count; i++)
            u8x1 += word.constant[i].kind == SGX535_FS_CONSTANT_UNIFORM_U8X1 &&
                    word.constant[i].value == UNIFORM_BASE;
        CHECK(u8x1 == 1u);
        if (dump)
            print_variant(rgbx ? "rgbx x scalar alpha" : "texel x scalar alpha", &word);
        unsigned exact_max = 0, off_grid_max = 0;
        for (unsigned a = 0; a < 257; a++)
            for (unsigned t = 0; t < 256; t += 4)
                for (unsigned s = 0; s < 4; s++) {
                    struct texenv_quad q = {.blend_color = 0};
                    uint32_t got[4], ref[4];
                    /* 256: off the grid, 0.5 */
                    q.u[0] = a < 256 ? (float)a / 255.0f : 0.5f;
                    for (unsigned p = 0; p < 4; p++)
                        q.t[p] = spread(t + p, steps[s]);
                    if (!texenv_run(&word, &q, got, NULL) || !texenv_run(&f32, &q, ref, NULL)) {
                        CHECK(false);
                        return;
                    }
                    for (unsigned p = 0; p < 4; p++)
                        for (unsigned i = 0; i < 4; i++) {
                            const unsigned d =
                                (unsigned)abs((int)byte_at(got[p], i) - (int)byte_at(ref[p], i));
                            if (a < 256)
                                exact_max = umax(exact_max, d);
                            else
                                off_grid_max = umax(off_grid_max, d);
                            CHECK(
                                a == 256 ||
                                byte_at(got[p], i) ==
                                    (rgbx && i == 3 ? a : (a * byte_at(q.t[p], i) + 127u) / 255u));
                        }
                }
        CHECK(exact_max == 0 && off_grid_max <= 1);
        if (dump)
            printf("%s: every alpha byte x texel byte, max error vs the F32 program %u, off the "
                   "grid (0.5) %u\n",
                   rgbx ? "rgbx x scalar alpha" : "texel x scalar alpha", exact_max, off_grid_max);
    }
}

/* A colour whose alpha is the fourth source (QuakeSpasm's fullbright world: texel x lightmap x 8,
 * or x 2, plus the fullbright texel, here COL0, the alpha its Alpha uniform) keeps the F32 program
 * and marks alpha_dead_bytes; under key alpha_dead (sgx535_fs_alpha_dead: no alpha test, logic op,
 * stencil-erratum object or blend whose colour factors take the source's alpha, an RGB8 target or
 * a mask without alpha) the alpha is R's:
 * the chained ADD form, its words pinned: R doubled for x 8 (the dead alpha half not doubled, R
 * alone: the second instruction), R, G and B within two steps of GL and of the F32 program
 * over every byte pair, exact for x 2; the same with each sum one MAD (Mesa's late fusion), and
 * the F32 body for a MAD source with a modifier. A colour whose byte form takes a SOP2 for its alpha
 * alone marks alpha_values and loses it under the key, its R, G and B unchanged. */
static void color_word_alpha_dead(void)
{
    static const struct sgx535_fs_epilogue_key rgb8 = {.target = SGX535_FS_TARGET_RGB8,
                                                       .colormask = 15},
                                               masked = {.target = SGX535_FS_TARGET_B8G8R8A8,
                                                         .colormask = 7};
    struct sgx535_fs_epilogue_key k = rgb8;
    CHECK(sgx535_fs_alpha_dead(&rgb8) && sgx535_fs_alpha_dead(&masked));
    k.target = SGX535_FS_TARGET_B8G8R8A8;
    CHECK(!sgx535_fs_alpha_dead(&k));
    k = rgb8, k.alpha_test = 1;
    CHECK(!sgx535_fs_alpha_dead(&k));
    for (unsigned factor = SGX535_FS_ZERO; factor <= SGX535_FS_SRC_ALPHA_SATURATE; factor++) {
        const bool alpha = factor == SGX535_FS_SRC_ALPHA ||
                           factor == SGX535_FS_ONE_MINUS_SRC_ALPHA ||
                           factor == SGX535_FS_SRC_ALPHA_SATURATE;
        k = rgb8, k.blend = 1, k.alpha_src = k.alpha_dst = SGX535_FS_SRC_ALPHA;
        k.rgb_src = (uint8_t)factor;
        CHECK(sgx535_fs_alpha_dead(&k) == !alpha);
        k.rgb_src = SGX535_FS_ONE, k.rgb_dst = (uint8_t)factor;
        CHECK(sgx535_fs_alpha_dead(&k) == !alpha);
        k.target = SGX535_FS_TARGET_B8G8R8A8;
        CHECK(!sgx535_fs_alpha_dead(&k));
    }
    k = rgb8, k.logic = 1;
    CHECK(!sgx535_fs_alpha_dead(&k));
    k = rgb8, k.stencil_pt = 1;
    CHECK(!sgx535_fs_alpha_dead(&k));
    static const unsigned steps[4][2] = {{85, 51}, {37, 101}, {255, 1}, {1, 255}};
    for (unsigned e = 0; e < 2; e++) {
        static struct sgx535_fs_variant word, f32;
        const unsigned env = e ? ENV_FULLBRIGHT2 : ENV_FULLBRIGHT8, bound = e ? 0u : 2u;
        struct builder b = {.n = 0}, r = {.n = 0};
        const uint32_t n = texenv_program(&b, env, false, true, false, false),
                       nr = texenv_program(&r, env, false, true, true, false);
        struct sgx535_fs_key key = texenv_key(COLOUR_PACKED);
        uint8_t channels;
        CHECK(sgx535_fs_color_uniform(b.ir, n, &channels, NULL) == (int32_t)UNIFORM_BASE &&
              channels == 8u);
        key.unorm_uniform = UNIFORM_BASE + 1u, key.unorm_channels = channels;
        CHECK(texenv_link(b.ir, n, &key, &rgb8, &f32) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_FLOAT && body.alpha_dead_bytes);
        key.alpha_dead = 1;
        CHECK(texenv_link(b.ir, n, &key, &rgb8, &word) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_CHAINED_WORD && !body.alpha_dead_bytes &&
              body.color_doubles == (e ? 0u : 2u) && word.instruction_count == (e ? 2u : 4u));
        static const uint32_t x8[8] = {0xa0000082u, 0x80a00288u, 0x00200000u, 0x81808800u,
                                       0x00400081u, 0x81808800u, 0x20000100u, 0x81848805u},
                              x2[4] = {0xa0000082u, 0x80a00288u, 0x20000000u, 0x81848805u};
        CHECK(e ? !memcmp(word.words, x2, sizeof(x2)) : !memcmp(word.words, x8, sizeof(x8)));
        /* the same sum as Mesa's late fusion leaves it (fs_nir.c): each product only added is
         * one MAD with its add, the chained ADD form word for word */
        {
            static struct builder fused, modded;
            static struct sgx535_fs_variant fword;
            CHECK(fuse_adds(&fused, &b, n) == 3u);
            CHECK(texenv_link(fused.ir, n, &key, &rgb8, &fword) == SGX535_FS_OK &&
                  body.color_form == SGX535_FS_COLOR_CHAINED_WORD &&
                  fword.instruction_count == word.instruction_count &&
                  !memcmp(fword.words, word.words, 8u * word.instruction_count));
            /* a MAD source with a modifier (a negated factor or addend) has no byte form: the
             * colour keeps the F32 body */
            for (unsigned s = 0; s < 3; s++) {
                modded = fused;
                for (uint32_t i = 0; i < n; i++)
                    if (modded.ir[i].op == SGX535_FS_MAD) {
                        modded.ir[i].mod[s] = SGX535_USE_NEG;
                        break;
                    }
                CHECK(texenv_link(modded.ir, n, &key, &rgb8, &fword) == SGX535_FS_OK &&
                      body.color_form == SGX535_FS_COLOR_FLOAT);
            }
        }
        key.alpha_dead = 0;
        CHECK(texenv_link(r.ir, nr, &key, &rgb8, &f32) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_FLOAT);
        if (dump)
            print_variant(e ? "fullbright x 2, alpha dead" : "fullbright x 8, alpha dead", &word);
        unsigned exact_max = 0, f32_max = 0;
        for (unsigned c = 0; c < 256; c++)
            for (unsigned t = 0; t < 256; t += 4)
                for (unsigned s = 0; s < 4; s++) {
                    struct texenv_quad q = {.blend_color = 0};
                    uint32_t got[4], ref[4];
                    for (unsigned p = 0; p < 4; p++) {
                        q.c[p] = spread(c, steps[s][0]), q.t[p] = spread(t + p, steps[s][1]);
                        q.t1[p] = spread(7u * c + 13u + 13u * p, steps[s][0]);
                    }
                    for (unsigned i = 0; i < 4; i++)
                        q.u[i] = (float)byte_at(q.t[0], i) / 255.0f;
                    if (!texenv_run(&word, &q, got, NULL) || !texenv_run(&f32, &q, ref, NULL)) {
                        CHECK(false);
                        return;
                    }
                    for (unsigned p = 0; p < 4; p++)
                        for (unsigned i = 0; i < 3; i++) {
                            const unsigned x = byte_at(got[p], i),
                                           want = combine_exact(env, i, byte_at(q.c[p], i),
                                                                byte_at(q.t[p], i),
                                                                byte_at(q.t1[p], i));
                            exact_max = umax(exact_max, (unsigned)abs((int)x - (int)want));
                            f32_max =
                                umax(f32_max, (unsigned)abs((int)x - (int)byte_at(ref[p], i)));
                        }
                }
        CHECK(exact_max <= bound && f32_max <= bound);
        if (dump)
            printf("%s, alpha dead (%u instructions): R, G and B of every 256x256 bytes, max "
                   "error vs GL %u, vs the F32 program %u\n",
                   e ? "fullbright x 2" : "fullbright x 8", word.instruction_count, exact_max,
                   f32_max);
    }
    /* R, G and B of a byte form are the same bytes without the alpha: a lightmap whose alpha is the
     * uniform colour's, alone, fogged and added to the target, and a fogged texel */
    static const struct {
        unsigned env, with, dead;
        int fog;
        bool add;
    } saved[] = {{ENV_LIGHTMAP, 2, 1, -1, false},
                 {ENV_LIGHTMAP, 3, 2, -1, true},
                 {ENV_LIGHTMAP, 6, 5, FOG_LINEAR, false},
                 {ENV_REPLACE_RGB, 5, 4, FOG_LINEAR, false}};
    for (unsigned i = 0; i < sizeof(saved) / sizeof(saved[0]); i++) {
        static struct sgx535_fs_variant with, dead;
        struct builder b = {.n = 0};
        texenv_fog = saved[i].fog;
        const uint32_t n = texenv_program(&b, saved[i].env, false, true, false, true);
        texenv_fog = -1;
        struct sgx535_fs_key key = texenv_key(COLOUR_UNIFORM);
        if (saved[i].fog >= 0) {
            key.varying[3] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 1, 0};
            key.unorm_fog = FOG_COLOUR + 1u;
        }
        k = rgb8, k.blend = saved[i].add;
        k.rgb_src = k.rgb_dst = k.alpha_src = k.alpha_dst = SGX535_FS_ONE;
        CHECK(texenv_link(b.ir, n, &key, &k, &with) == SGX535_FS_OK && body.alpha_values &&
              !body.alpha_dead_bytes && with.instruction_count == saved[i].with);
        const uint32_t count = body.instruction_count + sgx535_fs_color_instructions(&body);
        CHECK(count + saved[i].add == with.instruction_count);
        key.alpha_dead = 1;
        CHECK(texenv_link(b.ir, n, &key, &k, &dead) == SGX535_FS_OK &&
              dead.instruction_count == saved[i].dead &&
              body.instruction_count + sgx535_fs_color_instructions(&body) + 1u == count);
        for (unsigned t = 0; t < 256; t++)
            for (unsigned t1 = 0; t1 < 256; t1 += 4) {
                struct texenv_quad q = {.blend_color = 0};
                float cb[16] = {0}, fogc[4];
                uint32_t got[4], ref[4];
                for (unsigned p = 0; p < 4; p++) {
                    q.t[p] = spread(t, 51), q.t1[p] = spread(t1 + p, 101);
                    q.o0[p] = spread(t + t1, 85);
                    fogc[p] = (float)((t * 3u + t1 * 7u + p) % 97u) / 64.0f - 0.2f;
                }
                for (unsigned c = 0; c < 4; c++) {
                    q.u[c] = cb[UNIFORM_BASE + c] = (float)(60u * (c + 1u)) / 255.0f;
                    cb[FOG_COLOUR + c] = 0.1f * (float)(5u + c);
                }
                cb[FOG_PARAMS] = -1.25f, cb[FOG_PARAMS + 1u] = 1.125f;
                if (saved[i].fog >= 0)
                    q.fogc = fogc, q.cb = cb;
                if (!texenv_run(&with, &q, ref, NULL) || !texenv_run(&dead, &q, got, NULL)) {
                    CHECK(false);
                    return;
                }
                for (unsigned p = 0; p < 4; p++)
                    CHECK(!((got[p] ^ ref[p]) & 0xffffffu));
            }
    }
    /* QuakeSpasm's wide world, alpha Alpha, 4 -> 3 instructions */
    {
        static struct sgx535_fs_variant with, dead;
        struct builder b = {.n = 0};
        const uint32_t n = texenv_program(&b, ENV_WIDE, false, true, false, true);
        struct sgx535_fs_key key = texenv_key(COLOUR_UNIFORM);
        CHECK(texenv_link(b.ir, n, &key, &rgb8, &with) == SGX535_FS_OK && !body.alpha_dead_bytes);
        key.alpha_dead = 1;
        CHECK(texenv_link(b.ir, n, &key, &rgb8, &dead) == SGX535_FS_OK &&
              with.instruction_count == 4u && dead.instruction_count == 3u);
    }
}

/* Mesa's real fixed-function programs (ff_fragment_shader.c, captured with ST_DEBUG=nir)
 * without and with the byte forms: a texel times the colour as
 * a uniform (glColor before glBegin: Doom's walls and flats) or as COL0 (a
 * colour per vertex), the texel or colour alone; words, temporaries, SA words and pixels per task
 * (the pixel PDS's sgx535_ordinary_secondary_dms). */
static unsigned pixels_per_task(const struct sgx535_fs_variant *v)
{
    struct sgx535_ordinary_secondary_dms dms;
    const uint32_t primary = v->constant_count || v->primary > 4u ? v->primary : 4u;
    return sgx535_ordinary_secondary_dms(primary, v->temps ? v->temps : 1u, v->constant_count, &dms)
               ? dms.pixels
               : 0u;
}
static void color_word_ff_programs(void)
{
    static const struct {
        const char *name;
        unsigned env, colour;
        bool alpha_test, lone_colour;
        uint32_t before, after; /* instructions */
    } forms[] = {
        {"texel x uniform (Doom walls)", ENV_MODULATE, COLOUR_UNIFORM, false, false, 10, 1},
        {"texel x uniform + alpha test (Doom sprites)", ENV_MODULATE, COLOUR_UNIFORM, true, false,
         13, 5},
        {"texel x COL0 (colour arrays)", ENV_MODULATE, COLOUR_UNORM, false, false, 10, 3},
        {"texel x COL0 + alpha test", ENV_MODULATE, COLOUR_UNORM, true, false, 13, 7},
        {"texel alone (replace)", ENV_REPLACE, COLOUR_UNORM, false, false, 1, 1},
        {"uniform alone (untextured glColor)", ENV_REPLACE, COLOUR_UNIFORM, false, true, 2, 1},
        {"COL0 alone (glxgears lit, poulscube)", ENV_REPLACE, COLOUR_UNORM, false, true, 2, 2},
        /* the colour iterated as one U8 dword from the vertex's BASE (V0) */
        {"texel x packed COL0", ENV_MODULATE, COLOUR_PACKED, false, false, 10, 1},
        {"texel x packed COL0 + alpha test", ENV_MODULATE, COLOUR_PACKED, true, false, 13, 5},
        {"packed COL0 alone", ENV_REPLACE, COLOUR_PACKED, false, true, 2, 1},
        /* GL_COMBINE MODULATE, RGB_SCALE 2: Quake's world in one pass (texel x lightmap x 2, the
         * alpha the lightmap's x the uniform colour's), its alias models (texel x smooth COL0
         * x 2), AssaultCube's world without its fog */
        {"Quake world: texel x lightmap x 2", ENV_LIGHTMAP, COLOUR_UNIFORM, false, false, 24, 2},
        {"texel x packed COL0 x 2 (Quake alias)", ENV_COMBINE2, COLOUR_PACKED, false, false, 21, 1},
        {"texel x COL0 x 2, flat", ENV_COMBINE2, COLOUR_UNORM, false, false, 21, 3},
        {"texel x packed COL0 x 2 + alpha test", ENV_COMBINE2, COLOUR_PACKED, true, false, 25, 5},
        /* Quake's view model: unit 0 the skin x COL0 x 2, unit 1 ADD a second texel (EMGD: V0
         * and two texels, three SOP2s) */
        {"Quake view model: texel x packed COL0 x 2 + texel", ENV_VMODEL, COLOUR_PACKED, false,
         false, 35, 2},
        {"Quake view model + alpha test", ENV_VMODEL, COLOUR_PACKED, true, false, 39, 5},
    };
    const struct sgx535_fs_epilogue_key atest = {
        .target = SGX535_FS_TARGET_RGB8, .colormask = 15, .alpha_test = 1};
    const struct sgx535_fs_epilogue_key opaque = {.target = SGX535_FS_TARGET_RGB8, .colormask = 15};
    for (unsigned f = 0; f < sizeof(forms) / sizeof(forms[0]); f++) {
        static struct sgx535_fs_variant v[2];
        struct builder b = {.n = 0};
        uint32_t n;
        if (forms[f].lone_colour) {
            uint16_t c[4];
            for (unsigned k = 0; k < 4; k++)
                c[k] =
                    forms[f].colour == COLOUR_UNIFORM
                        ? add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(UNIFORM_BASE + k)))
                        : add(&b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = (uint8_t)k));
            outputs(&b, c[0], c[1], c[2], c[3]);
            n = b.n;
        } else
            n = texenv_program(&b, forms[f].env, false, false, false,
                               forms[f].colour == COLOUR_UNIFORM);
        for (unsigned after = 0; after < 2; after++) {
            struct sgx535_fs_key key = texenv_key(forms[f].colour);
            if (!after)
                key.unorm = 0, key.unorm_uniform = 0,
                key.varying[0].packed = 0; /* the F32 programs before */
            if (forms[f].lone_colour)
                key.varying[1].components = 0;
            CHECK(texenv_link(b.ir, n, &key, forms[f].alpha_test ? &atest : &opaque, &v[after]) ==
                  SGX535_FS_OK);
        }
        CHECK(v[0].instruction_count == forms[f].before &&
              v[1].instruction_count == forms[f].after);
        if (dump)
            print_variant(forms[f].name, &v[1]);
        if (dump)
            printf("ff %s: %u -> %u instructions (phase2 %u -> %u), PA %u -> %u, temps %u -> %u, "
                   "SA %u -> %u, %u -> %u px/task\n",
                   forms[f].name, v[0].instruction_count, v[1].instruction_count, v[0].phase2,
                   v[1].phase2, v[0].primary, v[1].primary, v[0].temps, v[1].temps,
                   v[0].constant_count, v[1].constant_count, pixels_per_task(&v[0]),
                   pixels_per_task(&v[1]));
    }
}

/* A packed COL0 iterates from V0 as one U8 dword (EMGD's 0x0dc0a00f, USECOLFLOAT clear) and takes
 * no TC slot: the texture coordinate after it is TC0, as the vertex sends it after the BASE
 * colour; with the F32 colour (TC0) it is TC1. */
static void packed_colour_issues(void)
{
    static const unsigned colours[] = {COLOUR_PACKED, COLOUR_UNORM};
    for (unsigned m = 0; m < 2; m++) {
        static struct sgx535_fs_variant v;
        struct builder b = {.n = 0};
        const uint32_t n = texenv_program(&b, ENV_MODULATE, false, false, false, false);
        const struct sgx535_fs_key key = texenv_key(colours[m]);
        unsigned colour = 0, texel = 0;
        CHECK(texenv_link(b.ir, n, &key, NULL, &v) == SGX535_FS_OK);
        CHECK(sgx535_fs_tc(&key, 1) == (m ? 1u : 0u));
        for (uint32_t i = 0; i < v.iteration_count; i++) {
            const struct sgx535_fs_iteration *it = &v.iteration[i];
            if (it->texture) {
                texel++;
                CHECK((it->douti & 15u) == (m ? 1u : 0u) && (it->douti >> 12 & 15u) == 15u);
            } else {
                colour++;
                CHECK(it->douti == (m ? 0x0dc0000fu : 0x0dc0a00fu) && it->dwords == (m ? 4u : 1u));
            }
        }
        CHECK(colour == 1 && texel == 1);
    }
}

/* The PA layout is a running sum, as the hardware places the issues: a packed colour's dword at
 * pa0 and the texel right after it at pa1 (an even start put it at pa2, where the device's
 * SOP2 then missed it); the alpha test's ZABS right after the last issue (EMGD's
 * `pcoeff pa0, pa2` after a one-dword colour; ours after a one-dword texel). */
static void pa_layouts(void)
{
    static const struct {
        const char *name;
        unsigned colour;
        bool alpha_test;
        uint8_t iterations, pa[3], dwords[3], primary;
        const char *code; /* in the program's text */
    } cases[] = {
        {"packed COL0 + texel",
         COLOUR_PACKED,
         false,
         2,
         {0, 1},
         {1, 1},
         2,
         "sop2.skipinv.end o0, pa1, pa0"},
        {"texel + ZABS", COLOUR_UNIFORM, true, 2, {0, 1}, {1, 3}, 5, "pcoeff pa0, pa2"},
        {"packed COL0 + texel + ZABS",
         COLOUR_PACKED,
         true,
         3,
         {0, 1, 2},
         {1, 1, 3},
         6,
         "pcoeff pa1, pa3"},
        {"F32 COL0 + texel",
         COLOUR_UNORM,
         false,
         2,
         {0, 4},
         {4, 1},
         5,
         "sop2.skipinv.end o0, r0, pa4"},
    };
    const struct sgx535_fs_epilogue_key atest = {
        .target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15, .alpha_test = 1};
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        static struct sgx535_fs_variant v;
        struct builder b = {.n = 0};
        const uint32_t n = texenv_program(&b, ENV_MODULATE, false, false, false,
                                          cases[c].colour == COLOUR_UNIFORM);
        const struct sgx535_fs_key key = texenv_key(cases[c].colour);
        char text[2048] = "";
        CHECK(texenv_link(b.ir, n, &key, cases[c].alpha_test ? &atest : NULL, &v) == SGX535_FS_OK);
        CHECK(v.primary == cases[c].primary && v.iteration_count == cases[c].iterations);
        for (uint32_t i = 0; i < v.iteration_count && i < 3; i++)
            CHECK(v.iteration[i].pa == cases[c].pa[i] &&
                  v.iteration[i].dwords == cases[c].dwords[i]);
        for (uint32_t i = 0; i < v.instruction_count; i++) {
            char line[160];
            if (sgx535_sim_text(v.words[2 * i], v.words[2 * i + 1], line, sizeof(line)) &&
                strlen(text) + strlen(line) + 2 < sizeof(text))
                strcat(strcat(text, line), "\n");
        }
        CHECK(strstr(text, cases[c].code) != NULL);
        if (dump)
            print_variant(cases[c].name, &v);
    }
}

/* A flat COL0 x texel stays F32 (the driver packs only a smooth V0: where the issue after a flat
 * V0 lands is not proven; gl-1.3-texture-env passed on a device with its texel two dwords on):
 * its program, opaque and alpha-tested, is pinned byte for byte. */
static void flat_col0_f32(void)
{
    static const uint32_t opaque[] = {0xa0040080u, 0x40801c18u, 0xa0040103u,
                                      0x40801c24u, 0x20000004u, 0x80a40081u};
    static const uint32_t tested[] = {
        0xb0010302u, 0xf8300004u, 0xa0040080u, 0x40801c18u, 0xa0040103u, 0x40801c24u, 0x20000004u,
        0x80a00082u, 0xf0000082u, 0xf9340006u, 0x00000000u, 0xf8000140u, 0xa0000000u, 0x28a50001u};
    static const uint32_t douti[] = {0x09c0000fu, 0x0c00f101u, 0x0d80e00fu};
    static const uint8_t pa[] = {0, 4, 5};
    const struct sgx535_fs_epilogue_key atest = {
        .target = SGX535_FS_TARGET_B8G8R8A8, .colormask = 15, .alpha_test = 1};
    for (unsigned at = 0; at < 2; at++) {
        static struct sgx535_fs_variant v;
        struct builder b = {.n = 0};
        const uint32_t n = texenv_program(&b, ENV_MODULATE, false, false, false, false);
        struct sgx535_fs_key key = texenv_key(COLOUR_UNORM);
        key.varying[0].interp = SGX535_FS_FLAT;
        const uint32_t *words = at ? tested : opaque;
        const uint32_t count = at ? 7u : 3u;
        CHECK(texenv_link(b.ir, n, &key, at ? &atest : NULL, &v) == SGX535_FS_OK);
        CHECK(v.primary == (at ? 9u : 5u) && v.iteration_count == 2u + at &&
              v.instruction_count == count && !memcmp(v.words, words, count * 8u));
        for (uint32_t i = 0; i < v.iteration_count && i < 3; i++)
            CHECK(v.iteration[i].douti == douti[i] && v.iteration[i].pa == pa[i]);
    }
}

/* What stays F32: a colour the key does not mark (unclamped), a swizzled read (an RGB
 * texture's alpha of 1 is no factor: the product without it), arithmetic beyond the byte forms;
 * a packed colour's bytes then unpack in the texel order. */
static void color_word_refusals(void)
{
    static struct sgx535_fs_variant v;
    struct builder b = {.n = 0};
    uint32_t n = texenv_program(&b, ENV_MODULATE, false, false, false, false);
    struct sgx535_fs_key k = texenv_key(COLOUR_UNORM);
    k.sampler[0].swizzle[3] = SGX535_FS_SWIZZLE_ZERO;
    CHECK(texenv_link(b.ir, n, &k, NULL, &v) == SGX535_FS_OK &&
          body.color_form == SGX535_FS_COLOR_FLOAT);
    k.sampler[0].swizzle[3] = SGX535_FS_SWIZZLE_ONE;
    CHECK(texenv_link(b.ir, n, &k, NULL, &v) == SGX535_FS_OK &&
          body.color_form == SGX535_FS_COLOR_PACKED_WORD);
    {
        /* the alpha is the colour's exactly (the texel's byte 3 is never read), RGB within one
         * step of the F32 program, which reads the alpha as 1 */
        static struct sgx535_fs_variant ref;
        struct builder r = {.n = 0};
        const uint32_t nr = texenv_program(&r, ENV_MODULATE, false, false, true, false);
        unsigned seed = 7, worst = 0;
        CHECK(texenv_link(r.ir, nr, &k, NULL, &ref) == SGX535_FS_OK &&
              body.color_form == SGX535_FS_COLOR_FLOAT);
        for (unsigned round = 0; round < 1024; round++) {
            struct texenv_quad q = {.blend_color = 0};
            uint32_t got[4], want[4];
            for (unsigned p = 0; p < 4; p++)
                q.c[p] = rnd32(&seed), q.t[p] = rnd32(&seed);
            if (!texenv_run(&v, &q, got, NULL) || !texenv_run(&ref, &q, want, NULL)) {
                CHECK(false);
                break;
            }
            for (unsigned p = 0; p < 4; p++) {
                CHECK(byte_at(got[p], 3) == byte_at(q.c[p], 3) &&
                      byte_at(want[p], 3) == byte_at(q.c[p], 3));
                for (unsigned c = 0; c < 3; c++)
                    worst = umax(worst,
                                 (unsigned)abs((int)byte_at(got[p], c) - (int)byte_at(want[p], c)));
            }
        }
        CHECK(worst <= 1u);
    }
    /* a ONE from the format under a USE-bordered sampler is not 1 outside: its border word */
    k.sampler[0].wrap[0] = SGX535_FS_WRAP_BORDER;
    CHECK(texenv_link(b.ir, n, &k, NULL, &v) == SGX535_FS_OK &&
          body.color_form == SGX535_FS_COLOR_FLOAT);
    k = texenv_key(COLOUR_UNORM);
    k.unorm = 2; /* another varying */
    CHECK(texenv_link(b.ir, n, &k, NULL, &v) == SGX535_FS_OK &&
          body.color_form == SGX535_FS_COLOR_FLOAT);
    /* a colour alone stays the two packs */
    b.n = 0;
    {
        uint16_t c[4];
        for (unsigned i = 0; i < 4; i++)
            c[i] = add(&b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = (uint8_t)i));
        outputs(&b, c[0], c[1], c[2], c[3]);
    }
    k = texenv_key(COLOUR_UNORM);
    CHECK(texenv_link(b.ir, b.n, &k, NULL, &v) == SGX535_FS_OK &&
          body.color_form == SGX535_FS_COLOR_FLOAT && v.instruction_count == 2u);
    k = texenv_key(COLOUR_PACKED);
    CHECK(texenv_link(b.ir, b.n, &k, NULL, &v) == SGX535_FS_OK &&
          body.color_form == SGX535_FS_COLOR_WORD && v.instruction_count == 1u &&
          v.iteration[0].douti == 0x0dc0a00fu && v.primary <= 4u);
    /* flat: the one byte issue at the provoking vertex, moved */
    k.varying[0].interp = SGX535_FS_FLAT;
    CHECK(texenv_link(b.ir, b.n, &k, NULL, &v) == SGX535_FS_OK && v.instruction_count == 1u &&
          v.iteration_count == 1u && v.iteration[0].douti == 0x09c0a00fu && v.primary == 1u);
    {
        const struct texenv_quad q = {.c = {0x80ff4020u, 0xffffffffu, 0x00000000u, 0x7f010203u}};
        uint32_t o0[4];
        CHECK(texenv_run(&v, &q, o0, NULL) && !memcmp(o0, q.c, sizeof(o0)));
    }
    k.varying[0].interp = SGX535_FS_SMOOTH;
    /* the colour times 0.5: four unpacks of the packed colour, F32 math, two packs */
    b.n = 0;
    n = texenv_program(&b, ENV_COLOR_HALF, false, false, false, false);
    CHECK(texenv_link(b.ir, n, &k, NULL, &v) == SGX535_FS_OK &&
          body.color_form == SGX535_FS_COLOR_FLOAT);
    {
        const struct texenv_quad q = {.c = {0x80ff4020u, 0xffffffffu, 0x00000000u, 0x7f010203u}};
        uint32_t o0[4];
        CHECK(texenv_run(&v, &q, o0, NULL));
        if (dump)
            print_variant("colour x 0.5", &v);
        for (unsigned p = 0; p < 4; p++)
            for (unsigned lane = 0; lane < 4; lane++) {
                const unsigned c = q.c[p] >> 8u * lane & 0xffu, o = o0[p] >> 8u * lane & 0xffu;
                CHECK(o == c / 2u || o == (c + 1u) / 2u);
            }
    }
}

/* Products with uniforms of +0.0 and 1.0 (sgx535_fs_fold_products). */
/* Runs V with its constants for the uniforms CB. TEXEL0 and TEXEL1 are what the direct reads of the
 * two units give, of which V may have dropped one. */
static bool zero_run(const struct sgx535_fs_variant *v, const float *cb, uint32_t texel0,
                     uint32_t texel1, uint32_t out[4])
{
    struct sgx535_sim sim;
    memset(&sim, 0, sizeof(sim));
    for (uint32_t c = 1; c < v->constant_count; c++) {
        const struct sgx535_fs_constant *k = &v->constant[c];
        if (k->kind == SGX535_FS_CONSTANT_UNIFORM)
            memcpy(&sim.sa[c], &cb[k->value], 4);
        else if (k->kind == SGX535_FS_CONSTANT_LITERAL)
            sim.sa[c] = k->value;
        else if (k->kind == SGX535_FS_CONSTANT_UNIFORM_U8X1)
            sim.sa[c] = (uint32_t)lrintf(cb[k->value] * 255.0f) * 0x01010101u;
        else
            return false;
    }
    for (uint32_t i = 0; i < v->iteration_count; i++)
        for (unsigned p = 0; p < 4 && v->iteration[i].texture; p++)
            sim.pixel[p].pa[v->iteration[i].pa] = v->iteration[i].sampler ? texel1 : texel0;
    if (!sgx535_sim_run(&sim, v->words, v->instruction_count))
        return false;
    for (unsigned p = 0; p < 4; p++)
        out[p] = sim.pixel[p].o[0];
    return true;
}
/* A program reading Y (unit 0, R) and U, V (unit 1, R and G) directly from two two-component
 * varyings, as lever 2's split gives mpv's NV12 pass. */
static void zero_reads(struct builder *b, struct sgx535_fs_key *k, uint16_t *y, uint16_t *u,
                       uint16_t *v)
{
    uint16_t c[4], tex[2];
    memset(k, 0, sizeof(*k));
    for (unsigned s = 0; s < 2; s++) {
        k->varying[s] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2u, 0};
        k->sampler[s] = (struct sgx535_fs_sampler){.result = SGX535_FS_RESULT_U8X4};
        c[2 * s] = add(b, I(.op = SGX535_FS_INPUT, .index = (uint16_t)s, .comp = 0));
        c[2 * s + 1] = add(b, I(.op = SGX535_FS_INPUT, .index = (uint16_t)s, .comp = 1));
        tex[s] = add(b, I(.op = SGX535_FS_TEX, .index = (uint16_t)s, .dim = 2,
                          .src = {c[2 * s], c[2 * s + 1]}));
    }
    *y = add(b, I(.op = SGX535_FS_TEXC, .comp = 0, .src = {tex[0]}));
    *u = add(b, I(.op = SGX535_FS_TEXC, .comp = 0, .src = {tex[1]}));
    *v = add(b, I(.op = SGX535_FS_TEXC, .comp = 1, .src = {tex[1]}));
}
/* K's keys for the uniform values CB, as poulsback_fragment.c sets them; the products' dwords. */
static uint32_t product_keys(const struct builder *b, const float *cb, struct sgx535_fs_key *k)
{
    struct sgx535_fs_products p;
    sgx535_fs_products(b->ir, b->n, &p);
    sgx535_fs_product_bits(&p, cb, 64u, &k->zero_uniforms, &k->one_uniforms);
    return p.count;
}
/* A key of 0 and 1 never refuses a program its unfolded key compiles (sgx535_fs_compile falls back
 * to the unfolded compile): texel channels times a uniform each, as MULs, MADs onto the channel,
 * onto the uniform and onto 1.0, every way the uniforms hold 0, 1 and other values. */
static void zero_uniform_fallback(void)
{
    unsigned compiled = 0;
    for (unsigned form = 0; form < 4; form++) {
        struct builder b = {.n = 0};
        struct sgx535_fs_key k;
        uint16_t c[4], o[4];
        memset(&k, 0, sizeof(k));
        k.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2u, 0};
        k.sampler[0] = (struct sgx535_fs_sampler){.result = SGX535_FS_RESULT_U8X4};
        const uint16_t s = add(&b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0)),
                       t = add(&b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1)),
                       tex = add(&b, I(.op = SGX535_FS_TEX, .index = 0, .dim = 2, .src = {s, t})),
                       one = constf(&b, 1.0f);
        for (unsigned i = 0; i < 4; i++) {
            const uint16_t u = add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)i));
            c[i] = add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)i, .src = {tex}));
            const uint16_t addend = form == 1 ? c[i] : form == 2 ? u : one;
            o[i] = form ? add(&b, I(.op = SGX535_FS_MAD, .src = {c[i], u, addend}))
                        : add(&b, I(.op = SGX535_FS_MUL, .src = {c[i], u}));
        }
        outputs(&b, o[0], o[1], o[2], o[3]);
        struct sgx535_fs_products p;
        sgx535_fs_products(b.ir, b.n, &p);
        CHECK(p.count == 4u && sgx535_fs_compile(b.ir, b.n, &k, &body) == SGX535_FS_OK);
        for (uint32_t mask = 1; mask < 1u << 8; mask++) {
            k.zero_uniforms = mask & 15u, k.one_uniforms = mask >> 4;
            if (k.zero_uniforms & k.one_uniforms)
                continue;
            CHECK(sgx535_fs_compile(b.ir, b.n, &k, &body) == SGX535_FS_OK);
            compiled++;
        }
    }
    if (!dump)
        printf("zero uniforms: %u keys of 0 and 1 compile where the unfolded key does\n", compiled);
}
static void zero_uniform_products(void)
{
    /* mpv's BT.709 limited-range matrix (column-major mat3, then the offset): U -> R (dword 3)
     * and V -> B (dword 8) are +0.0 */
    static const float bt709[12] = {1.16438356f,  1.16438356f,  1.16438356f, 0.0f,
                                    -0.21324861f, 2.11240179f,  1.79274107f, -0.53290933f,
                                    0.0f,         -0.97294508f, 0.30148267f, -1.13340222f};
    static struct sgx535_fs_variant plain, folded;
    const struct sgx535_fs_epilogue_key ek = {.colormask = 15};
    struct builder b = {.n = 0};
    struct sgx535_fs_key k;
    uint16_t y, u, v, m[12], rgb[3];
    uint32_t before, after;
    zero_reads(&b, &k, &y, &u, &v);
    for (uint16_t d = 0; d < 12; d++)
        m[d] = add(&b, I(.op = SGX535_FS_UNIFORM, .index = d));
    for (unsigned c = 0; c < 3; c++) {
        const uint16_t a0 = add(&b, I(.op = SGX535_FS_MAD, .src = {u, m[3 + c], m[9 + c]})),
                       a1 = add(&b, I(.op = SGX535_FS_MAD, .src = {y, m[c], a0}));
        rgb[c] = add(&b, I(.op = SGX535_FS_MAD, .src = {v, m[6 + c], a1}));
    }
    outputs(&b, rgb[0], rgb[1], rgb[2], constf(&b, 1.0f));
    CHECK(sgx535_fs_compile(b.ir, b.n, &k, &body) == SGX535_FS_OK &&
          sgx535_fs_link(&body, &ek, &plain) == SGX535_FS_OK);
    /* the offsets are in it too: a sum may lose one */
    CHECK(product_keys(&b, bt709, &k) == 12u && __builtin_popcount(k.zero_uniforms) == 2 &&
          !k.one_uniforms);
    CHECK(sgx535_fs_compile(b.ir, b.n, &k, &body) == SGX535_FS_OK &&
          sgx535_fs_link(&body, &ek, &folded) == SGX535_FS_OK);
    before = plain.instruction_count;
    after = folded.instruction_count;
    CHECK(after + 2u == before);
    /* bit-exact: every Y, U, V byte pair class including 0 and 255, and a NaN offset (the
     * USSE's canonical NaN after the MADs either way; packs to 0) */
    static const uint8_t level[] = {0, 1, 16, 64, 127, 128, 200, 235, 240, 254, 255};
    unsigned exact = 0;
    for (unsigned nan = 0; nan < 2; nan++) {
        float cb[12];
        memcpy(cb, bt709, sizeof(cb));
        if (nan) {
            const uint32_t q = 0x7fc01234u;
            memcpy(&cb[9], &q, 4);
        }
        for (unsigned i = 0; i < sizeof(level); i++)
            for (unsigned j = 0; j < sizeof(level); j++)
                for (unsigned l = 0; l < sizeof(level); l++) {
                    uint32_t want[4], got[4];
                    const uint32_t pa0 = (uint32_t)level[i] << 16,
                                   pa1 = (uint32_t)level[j] << 16 | (uint32_t)level[l] << 8;
                    CHECK(zero_run(&plain, cb, pa0, pa1, want) &&
                          zero_run(&folded, cb, pa0, pa1, got));
                    CHECK(!memcmp(want, got, sizeof(want)));
                    exact++;
                }
    }

    /* other shapes: the uniform as either factor and the terms in another order (the
     * accumulation starting from a MUL), a dense matrix without zeros, and literal zeros */
    for (unsigned shape = 0; shape < 3; shape++) {
        static const float dense[12] = {0.9f, 1.1f,  1.2f, 0.1f,  -0.2f, 1.9f,
                                        1.6f, -0.5f, 0.2f, -0.8f, 0.3f,  -1.0f};
        struct builder s = {.n = 0};
        const float *cb = shape == 1 ? dense : bt709;
        zero_reads(&s, &k, &y, &u, &v);
        for (uint16_t d = 0; d < 12; d++)
            m[d] = shape == 2 && (d == 3 || d == 8)
                       ? constf(&s, 0.0f)
                       : add(&s, I(.op = SGX535_FS_UNIFORM, .index = d));
        for (unsigned c = 0; c < 3; c++) {
            const uint16_t a0 = add(&s, I(.op = SGX535_FS_MUL, .src = {m[6 + c], v})),
                           a1 = add(&s, I(.op = SGX535_FS_MAD, .src = {m[3 + c], u, a0})),
                           a2 = add(&s, I(.op = SGX535_FS_MAD, .src = {y, m[c], a1}));
            rgb[c] = add(&s, I(.op = SGX535_FS_ADD, .src = {a2, m[9 + c]}));
        }
        outputs(&s, rgb[0], rgb[1], rgb[2], constf(&s, 1.0f));
        k.zero_uniforms = 0;
        CHECK(sgx535_fs_compile(s.ir, s.n, &k, &body) == SGX535_FS_OK &&
              sgx535_fs_link(&body, &ek, &plain) == SGX535_FS_OK);
        /* literal zeros are not keyed: seven uniform products and the offsets */
        CHECK(product_keys(&s, cb, &k) == (shape == 2 ? 10u : 12u) &&
              __builtin_popcount(k.zero_uniforms) == (shape == 0 ? 2 : 0));
        CHECK(sgx535_fs_compile(s.ir, s.n, &k, &body) == SGX535_FS_OK &&
              sgx535_fs_link(&body, &ek, &folded) == SGX535_FS_OK);
        CHECK(shape ? folded.instruction_count == plain.instruction_count &&
                          !memcmp(folded.words, plain.words, 8u * plain.instruction_count)
                    : folded.instruction_count + 2u == plain.instruction_count);
        for (unsigned i = 0; i < sizeof(level); i++)
            for (unsigned j = 0; j < sizeof(level); j += 2) {
                uint32_t want[4], got[4];
                const uint32_t pa0 = (uint32_t)level[i] << 16,
                               pa1 = (uint32_t)level[j] << 16 | (uint32_t)level[10 - j] << 8;
                float vals[12];
                memcpy(vals, cb, sizeof(vals));
                CHECK(zero_run(&plain, vals, pa0, pa1, want) &&
                      zero_run(&folded, vals, pa0, pa1, got));
                CHECK(!memcmp(want, got, sizeof(want)));
            }
    }
    /* signed zeros: a negative coefficient times a zero texel makes the addend a folded MAD
     * forwards -0.0 where the MAD gave +0.0, and a folded MUL +0.0 where it gave -0.0; into a
     * colour (packed: 0 either way) they fold, into a reciprocal, a compare or the depth not */
    static const float neg[3] = {0.0f, -1.0f, 0.0f};
    for (unsigned use = 0; use < 4; use++) {
        struct builder s = {.n = 0};
        zero_reads(&s, &k, &y, &u, &v);
        const uint16_t z = add(&s, I(.op = SGX535_FS_UNIFORM, .index = 0)),
                       c = add(&s, I(.op = SGX535_FS_UNIFORM, .index = 1)),
                       acc = add(&s, I(.op = SGX535_FS_MUL, .src = {y, c})),
                       sum = add(&s, I(.op = SGX535_FS_MAD, .src = {u, z, acc})),
                       neg_u =
                           add(&s, I(.op = SGX535_FS_MUL, .mod = {SGX535_USE_NEG, 0},
                                     .src = {u, add(&s, I(.op = SGX535_FS_UNIFORM, .index = 2))})),
                       r = use == 1   ? op1(&s, SGX535_FS_RCP, sum)
                           : use == 2 ? op2(&s, SGX535_FS_SLT, sum, constf(&s, 0.0f))
                                      : sum,
                       g = use == 1 ? op1(&s, SGX535_FS_RCP, neg_u) : neg_u;
        outputs(&s, r, g, y, constf(&s, 1.0f));
        if (use == 3)
            add(&s, I(.op = SGX535_FS_OUTPUT, .index = SGX535_FS_DEPTH, .src = {sum}));
        struct sgx535_fs_products p;
        sgx535_fs_products(s.ir, s.n, &p);
        CHECK(use == 0   ? p.count == 3u && p.dword[0] == 1u && p.dword[1] == 0u && p.dword[2] == 2u
              : use == 1 ? p.count == 0u
                         : p.count == 1u && p.dword[0] == 2u);
        k.zero_uniforms = 0;
        CHECK(sgx535_fs_compile(s.ir, s.n, &k, &body) == SGX535_FS_OK &&
              sgx535_fs_link(&body, &ek, &plain) == SGX535_FS_OK);
        product_keys(&s, neg, &k);
        CHECK(k.zero_uniforms == (use == 0 ? 6u : use == 1 ? 0u : 1u));
        CHECK(sgx535_fs_compile(s.ir, s.n, &k, &body) == SGX535_FS_OK &&
              sgx535_fs_link(&body, &ek, &folded) == SGX535_FS_OK);
        CHECK(use == 1   ? folded.instruction_count == plain.instruction_count
              : use == 0 ? folded.instruction_count < plain.instruction_count
                         : folded.instruction_count <= plain.instruction_count);
        for (unsigned t = 0; use < 3 && t < 4; t++) {
            uint32_t want[4], got[4];
            const uint32_t pa0 = (t & 1u ? 200u : 0u) << 16, pa1 = (t & 2u ? 99u : 0u) << 16;
            CHECK(zero_run(&plain, neg, pa0, pa1, want) && zero_run(&folded, neg, pa0, pa1, got));
            CHECK(!memcmp(want, got, sizeof(want)));
        }
    }
    /* a border colour and a float texel may be infinite; control flow */
    {
        struct builder s = {.n = 0};
        struct sgx535_fs_products p;
        zero_reads(&s, &k, &y, &u, &v);
        const uint16_t z = add(&s, I(.op = SGX535_FS_UNIFORM, .index = 0)),
                       sum = add(&s, I(.op = SGX535_FS_MAD, .src = {u, z, y}));
        outputs(&s, sum, v, y, constf(&s, 1.0f));
        sgx535_fs_products(s.ir, s.n, &p);
        CHECK(p.count == 1u && p.units == 2u);
        for (unsigned form = SGX535_FS_RESULT_U8X4; form <= SGX535_FS_RESULT_U16X4; form++) {
            struct sgx535_fs_sampler read = {.result = (uint8_t)form};
            CHECK(sgx535_fs_sampler_finite(&read) ==
                  (form != SGX535_FS_RESULT_F32 && form != SGX535_FS_RESULT_F16X4 &&
                   form != SGX535_FS_RESULT_F32X4 && form != SGX535_FS_RESULT_D24S8));
            read.wrap[1] = SGX535_FS_WRAP_BORDER;
            CHECK(!sgx535_fs_sampler_finite(&read));
        }
        s.n -= 4;
        const uint16_t flag = add(&s, I(.op = SGX535_FS_UNIFORM, .index = 2));
        add(&s, I(.op = SGX535_FS_IF, .src = {flag}));
        add(&s, I(.op = SGX535_FS_ENDIF));
        outputs(&s, sum, v, y, constf(&s, 1.0f));
        sgx535_fs_products(s.ir, s.n, &p);
        CHECK(p.count == 0u);
    }
    /* a factor of N uniforms' product is finite while they are at most 2^16: seven, not eight. -0.0
     * and a dword past the buffer give no key, as other reads of it may tell them from +0.0. */
    for (unsigned factors = 7; factors < 9; factors++) {
        struct builder s = {.n = 0};
        struct sgx535_fs_products p;
        const float values[9] = {-0.0f, 2.0f, 2.0f, 2.0f, 2.0f, 2.0f, 2.0f, 2.0f, 2.0f};
        uint32_t zero, one;
        zero_reads(&s, &k, &y, &u, &v);
        const uint16_t half = constf(&s, 0.5f);
        uint16_t c = add(&s, I(.op = SGX535_FS_MIN, .src = {y, half}));
        for (unsigned j = 1; j <= factors; j++)
            c = op2(&s, SGX535_FS_MUL, c,
                    op2(&s, SGX535_FS_MIN,
                        add(&s, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)j)),
                        constf(&s, 65536.0f)));
        c = op2(&s, SGX535_FS_MUL, c, add(&s, I(.op = SGX535_FS_UNIFORM)));
        outputs(&s, c, half, half, half);
        sgx535_fs_products(s.ir, s.n, &p);
        CHECK(p.count == (factors == 7u) && (!p.count || !p.dword[0]));
        sgx535_fs_product_bits(&p, values, 9u, &zero, &one);
        CHECK(!zero && !one);
        const float held[9] = {0};
        sgx535_fs_product_bits(&p, held, 9u, &zero, &one);
        CHECK(zero == p.count && !one);
        sgx535_fs_product_bits(&p, held, 7u, &zero, &one); /* dword 7 is past it */
        CHECK(!zero && !one);
        sgx535_fs_product_bits(&p, NULL, 0u, &zero, &one);
        CHECK(!zero && !one);
    }
    /* through MIN, MAX and a SEL's values, with infinite, signed-zero and NaN addends: folded
     * and shorter, and the same colour */
    {
        struct builder s = {.n = 0};
        zero_reads(&s, &k, &y, &u, &v);
        const uint16_t z = add(&s, I(.op = SGX535_FS_UNIFORM, .index = 0)),
                       c = add(&s, I(.op = SGX535_FS_UNIFORM, .index = 1)),
                       w = add(&s, I(.op = SGX535_FS_UNIFORM, .index = 2)),
                       s1 = add(&s, I(.op = SGX535_FS_MAD, .src = {u, z, c})),
                       s2 = add(&s,
                                I(.op = SGX535_FS_MAD,
                                  .src = {add(&s, I(.op = SGX535_FS_UNIFORM, .index = 3)), v, y}));
        outputs(&s, op2(&s, SGX535_FS_MIN, s1, y), op2(&s, SGX535_FS_MAX, s2, w),
                add(&s, I(.op = SGX535_FS_SEL, .src = {v, s1, s2})), constf(&s, 1.0f));
        const uint32_t inf = 0x7f800000u, ninf = 0xff800000u, nzero = 0x80000000u,
                       qnan = 0x7fc01234u, half = 0x3f000000u, two = 0x40000000u;
        const uint32_t addend[] = {0x3e800000u, nzero, inf, ninf, qnan, two},
                       other[] = {half, nzero, qnan};
        float cb[4] = {0.0f, 0.25f, 0.25f, 0.0f};
        k.zero_uniforms = 0;
        CHECK(sgx535_fs_compile(s.ir, s.n, &k, &body) == SGX535_FS_OK &&
              sgx535_fs_link(&body, &ek, &plain) == SGX535_FS_OK);
        CHECK(product_keys(&s, cb, &k) == 3u && k.zero_uniforms == 5u && !k.one_uniforms);
        CHECK(sgx535_fs_compile(s.ir, s.n, &k, &body) == SGX535_FS_OK &&
              sgx535_fs_link(&body, &ek, &folded) == SGX535_FS_OK);
        CHECK(folded.instruction_count < plain.instruction_count);
        for (unsigned i = 0; i < sizeof(addend) / sizeof(addend[0]); i++)
            for (unsigned j = 0; j < sizeof(other) / sizeof(other[0]); j++) {
                memcpy(&cb[1], &addend[i], 4);
                memcpy(&cb[2], &other[j], 4);
                for (unsigned l = 0; l < sizeof(level); l += 2)
                    for (unsigned t = 0; t < sizeof(level); t += 2) {
                        uint32_t want[4], got[4];
                        const uint32_t pa0 = (uint32_t)level[l] << 16,
                                       pa1 = (uint32_t)level[t] << 16 | (uint32_t)level[10 - l]
                                                                            << 8;
                        CHECK(zero_run(&plain, cb, pa0, pa1, want) &&
                              zero_run(&folded, cb, pa0, pa1, got));
                        CHECK(!memcmp(want, got, sizeof(want)));
                    }
            }
    }
    /* a fold that costs a colour form keeps the unfolded program: texel x a uniform colour is
     * one byte instruction (unorm_uniform, as the draw keys it), with a +0.0 channel F32 code
     * and its pack (4, 6, 8 instructions); without the byte form the fold is shorter */
    {
        struct builder s = {.n = 0};
        static struct sgx535_fs_program with;
        struct sgx535_fs_products p;
        uint16_t mul[4];
        uint8_t channels = 0;
        memset(&k, 0, sizeof(k));
        k.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2u, 0};
        k.sampler[0] = (struct sgx535_fs_sampler){.result = SGX535_FS_RESULT_U8X4};
        const uint16_t c0 = add(&s, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0)),
                       c1 = add(&s, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1)),
                       t = add(&s, I(.op = SGX535_FS_TEX, .index = 0, .dim = 2, .src = {c0, c1}));
        for (uint16_t i = 0; i < 4; i++)
            mul[i] =
                add(&s, I(.op = SGX535_FS_MUL,
                          .src = {add(&s, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)i, .src = {t})),
                                  add(&s, I(.op = SGX535_FS_UNIFORM, .index = i))}));
        outputs(&s, mul[0], mul[1], mul[2], mul[3]);
        const int32_t first = sgx535_fs_color_uniform(s.ir, s.n, &channels, NULL);
        sgx535_fs_products(s.ir, s.n, &p);
        CHECK(first == 0 && p.count == 4u);
        for (unsigned unorm = 0; unorm < 2; unorm++) {
            k.unorm_uniform = (uint16_t)(unorm ? first + 1 : 0);
            k.unorm_channels = unorm ? channels : 0u;
            k.zero_uniforms = 0;
            CHECK(sgx535_fs_compile(s.ir, s.n, &k, &body) == SGX535_FS_OK &&
                  sgx535_fs_link(&body, &ek, &plain) == SGX535_FS_OK);
            CHECK(plain.instruction_count == (unorm ? 1u : 10u));
            static const uint16_t zeros[] = {7u, 6u, 8u, 15u}; /* black, red, A = 0, all */
            for (unsigned z = 0; z < sizeof(zeros) / sizeof(zeros[0]); z++) {
                k.zero_uniforms = zeros[z];
                CHECK(sgx535_fs_compile(s.ir, s.n, &k, &with) == SGX535_FS_OK &&
                      sgx535_fs_link(&with, &ek, &folded) == SGX535_FS_OK);
                CHECK(unorm ? folded.instruction_count == 1u &&
                                  with.instruction_count == body.instruction_count &&
                                  !memcmp(with.words, body.words, 8u * body.instruction_count)
                            : folded.instruction_count < plain.instruction_count);
            }
        }
    }
    if (!dump)
        printf("zero uniforms: NV12 %u -> %u instructions, %u pixel quads bit-exact; signed zeros "
               "and refusals\n",
               before, after, exact);
}

/* texel x (ambient + light map x diffuse), its alpha the texel's x a scalar behind DIFFUSE, as a
 * linker packs one. With ambient 0 the uniform colour is DIFFUSE and the scalar, all of it bytes;
 * with diffuse 1 as well the scalar alone. What is left of the light, light map x 1.0 + ambient, is
 * the ADD's sum word for word, and no other FMAD is. */
static void wall_of_ones(void)
{
    enum { AMBIENT = 1, DIFFUSE = 4, OTHER = 9 };
    static struct sgx535_fs_variant sum, v;
    static struct sgx535_fs_instruction ir[SGX535_FS_MAX_INSTRUCTIONS];
    struct builder b = {.n = 0};
    struct sgx535_fs_products p;
    struct sgx535_fs_key k = texenv_key(COLOUR_UNIFORM);
    uint16_t texel[2], c[4];
    uint32_t zero = 0, one = 0, added = 0;
    uint8_t channels;
    bool bytes;
    for (uint16_t u = 0; u < 2; u++)
        texel[u] = add(
            &b,
            I(.op = SGX535_FS_TEX, .dim = 2, .index = u,
              .src = {add(&b, I(.op = SGX535_FS_INPUT, .index = (uint16_t)(u + 1), .comp = 0)),
                      add(&b, I(.op = SGX535_FS_INPUT, .index = (uint16_t)(u + 1), .comp = 1))}));
    for (uint16_t i = 0; i < 4; i++) {
        const uint16_t t = add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)i, .src = {texel[0]}));
        const uint16_t d = add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(DIFFUSE + i)));
        uint16_t light = d;
        if (i < 3)
            light = add(
                &b,
                I(.op = SGX535_FS_MAD,
                  .src = {add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)i, .src = {texel[1]})),
                          d,
                          add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(AMBIENT + i)))}));
        c[i] = op2(&b, SGX535_FS_MUL, t, light);
    }
    outputs(&b, c[0], c[1], c[2], c[3]);
    sgx535_fs_products(b.ir, b.n, &p);
    CHECK(p.count == 7u);
    for (unsigned i = 0; i < p.count; i++) {
        const bool ambient = p.dword[i] < AMBIENT + 3u;
        added |= (uint32_t)ambient << i;
        one |= (uint32_t)(!ambient && p.dword[i] != DIFFUSE + 3u) << i;
    }
    zero = added;
    CHECK(p.terms == added && __builtin_popcount(added) == 3);
    sgx535_fs_fold_products(b.ir, b.n, zero, 0, ir);
    CHECK(sgx535_fs_color_uniform(ir, b.n, &channels, &bytes) == DIFFUSE && channels == 15u &&
          bytes);
    sgx535_fs_fold_products(b.ir, b.n, zero, one, ir);
    CHECK(sgx535_fs_color_uniform(ir, b.n, &channels, &bytes) == DIFFUSE && channels == 8u &&
          bytes);
    k.unorm_uniform = DIFFUSE + 1u, k.unorm_channels = 15u;
    CHECK(texenv_link(b.ir, b.n, &k, NULL, &v) == SGX535_FS_OK &&
          body.color_form == SGX535_FS_COLOR_FLOAT);
    k.zero_uniforms = zero, k.one_uniforms = one;
    CHECK(texenv_link(b.ir, b.n, &k, NULL, &v) == SGX535_FS_OK &&
          body.color_form != SGX535_FS_COLOR_FLOAT && v.instruction_count <= 2u);

    /* a colour that bytes take in part: 1 - uniform is no byte source */
    b.n = 0;
    const uint16_t x =
        add(&b, I(.op = SGX535_FS_TEX, .dim = 2,
                  .src = {add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0)),
                          add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1))}));
    for (uint16_t i = 0; i < 4; i++) {
        const uint16_t u = add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(DIFFUSE + i)));
        const uint16_t rest =
            add(&b, I(.op = SGX535_FS_MAD, .src = {u, constf(&b, -1.0f), constf(&b, 1.0f)}));
        c[i] = add(&b, I(.op = SGX535_FS_MAD,
                         .src = {add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)i, .src = {x})),
                                 rest, u}));
    }
    outputs(&b, c[0], c[1], c[2], c[3]);
    CHECK(sgx535_fs_color_uniform(b.ir, b.n, &channels, &bytes) == DIFFUSE && channels == 15u &&
          !bytes);
    /* a constant alpha leaves the colour to bytes where the target has none, a constant that is
     * added to a product does not */
    for (unsigned summed = 0; summed < 2; summed++) {
        b.n = 0;
        const uint16_t t =
            add(&b, I(.op = SGX535_FS_TEX, .dim = 2,
                      .src = {add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0)),
                              add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1))}));
        const uint16_t half = constf(&b, 0.5f);
        for (uint16_t i = 0; i < 3; i++) {
            c[i] = op2(&b, SGX535_FS_MUL,
                       add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)i, .src = {t})),
                       add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(DIFFUSE + i))));
            if (summed)
                c[i] = op2(&b, SGX535_FS_ADD, c[i], half);
        }
        outputs(&b, c[0], c[1], c[2], half);
        CHECK(sgx535_fs_color_uniform(b.ir, b.n, &channels, &bytes) == DIFFUSE && channels == 7u &&
              bytes == !summed);
        k = texenv_key(COLOUR_UNIFORM);
        k.unorm_uniform = DIFFUSE + 1u, k.unorm_channels = channels, k.alpha_dead = 1;
        CHECK(texenv_link(b.ir, b.n, &k, NULL, &v) == SGX535_FS_OK &&
              (body.color_form != SGX535_FS_COLOR_FLOAT) == bytes);
    }

    /* texel + uniform, as an ADD and as an FMAD by a constant on either side */
    static const struct {
        float factor;
        uint8_t texel, uniform; /* their modifiers */
        bool sum;
    } form[] = {{1.0f, 0, 0, true},
                {0.5f, 0, 0, false},
                {-1.0f, 0, 0, false},
                {1.0f, SGX535_USE_NEG, 0, false},
                {1.0f, 0, SGX535_USE_NEG, false}};
    for (unsigned f = 0; f <= 2 * sizeof(form) / sizeof(form[0]); f++) {
        b.n = 0;
        const uint16_t t =
            add(&b, I(.op = SGX535_FS_TEX, .dim = 2,
                      .src = {add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 0)),
                              add(&b, I(.op = SGX535_FS_INPUT, .index = 1, .comp = 1))}));
        const uint16_t factor = constf(&b, f ? form[(f - 1u) / 2u].factor : 0.25f);
        for (uint16_t i = 0; i < 4; i++) {
            const uint16_t y = add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)i, .src = {t}));
            const uint16_t u = add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(OTHER + i)));
            struct sgx535_fs_instruction mad = {
                .op = SGX535_FS_MAD, .src = {f & 1u ? y : factor, f & 1u ? factor : y, u}};
            if (f)
                mad.mod[f & 1u ? 0 : 1] = form[(f - 1u) / 2u].texel,
                                     mad.mod[2] = form[(f - 1u) / 2u].uniform;
            c[i] = f ? add(&b, mad) : op2(&b, SGX535_FS_ADD, y, u);
        }
        outputs(&b, c[0], c[1], c[2], c[3]);
        k = texenv_key(COLOUR_UNIFORM);
        k.unorm_uniform = OTHER + 1u;
        struct sgx535_fs_variant *out = f ? &v : &sum;
        CHECK(texenv_link(b.ir, b.n, &k, NULL, out) == SGX535_FS_OK);
        CHECK((body.color_form != SGX535_FS_COLOR_FLOAT) == (!f || form[(f - 1u) / 2u].sum));
        if (f && form[(f - 1u) / 2u].sum)
            CHECK(v.instruction_count == sum.instruction_count &&
                  !memcmp(v.words, sum.words, 8u * sum.instruction_count));
    }
}

/* Random sums and products of texel channels, constants and uniforms that hold 0, 1 and values that
 * make a wrong fold visible: the folded program stores what the whole one does. */
static void random_products(unsigned *seed)
{
    static const float value[] = {0.0f, 0.0f,  1.0f,  1.0f,     -1.0f,     0.5f,
                                  2.0f, 1e30f, -0.0f, INFINITY, -INFINITY, NAN};
    static const uint8_t op[] = {SGX535_FS_MUL, SGX535_FS_MAD, SGX535_FS_MAD,
                                 SGX535_FS_ADD, SGX535_FS_MIN, SGX535_FS_MAX};
    const struct sgx535_fs_epilogue_key ek = {.colormask = 15};
    static struct sgx535_fs_variant plain, folded;
    unsigned shorter = 0;
    for (unsigned n = 0; n < 20000; n++) {
        struct builder b = {.n = 0};
        struct sgx535_fs_key k;
        uint16_t v[32];
        uint32_t count = 3, want[4], got[4];
        float cb[64] = {0};
        zero_reads(&b, &k, &v[0], &v[1], &v[2]);
        v[count++] = constf(&b, 0.5f);
        v[count++] = constf(&b, 1e30f);
        for (uint16_t d = 0; d < 8; d++) {
            cb[d] = value[(unsigned)rnd(seed) % (sizeof(value) / sizeof(value[0]))];
            v[count++] = add(&b, I(.op = SGX535_FS_UNIFORM, .index = d));
        }
        for (unsigned j = 0; j < 10; j++) {
            struct sgx535_fs_instruction in = {.op = op[(unsigned)rnd(seed) % sizeof(op)]};
            for (unsigned s = 0; s < sgx535_fs_sources(&in); s++) {
                /* mostly a uniform by a texel or by what came last */
                const unsigned from = (unsigned)rnd(seed) % 8u;
                in.src[s] = s == 1 && from ? v[5u + (unsigned)rnd(seed) % 8u]
                            : from & 1u    ? v[count - 1u - (unsigned)rnd(seed) % 3u]
                                           : v[(unsigned)rnd(seed) % count];
                in.mod[s] = (uint8_t)((unsigned)rnd(seed) % 8u ? 0 : SGX535_USE_NEG);
            }
            v[count++] = add(&b, in);
        }
        outputs(&b, v[count - 1u], v[count - 2u], v[count - 3u], v[count - 4u]);
        CHECK(sgx535_fs_compile(b.ir, b.n, &k, &body) == SGX535_FS_OK &&
              sgx535_fs_link(&body, &ek, &plain) == SGX535_FS_OK);
        product_keys(&b, cb, &k);
        if (!(k.zero_uniforms | k.one_uniforms))
            continue;
        CHECK(sgx535_fs_compile(b.ir, b.n, &k, &body) == SGX535_FS_OK &&
              sgx535_fs_link(&body, &ek, &folded) == SGX535_FS_OK);
        shorter += folded.instruction_count < plain.instruction_count;
        for (unsigned r = 0; r < 4; r++) {
            const uint32_t pa0 = r ? rnd32(seed) : 0, pa1 = r ? rnd32(seed) : 0;
            CHECK(zero_run(&plain, cb, pa0, pa1, want) && zero_run(&folded, cb, pa0, pa1, got));
            CHECK(!memcmp(want, got, sizeof(want)));
        }
    }
    CHECK(shorter > 1000u);
    if (!dump)
        printf("random products: %u of 20000 programs fold shorter and store the same\n", shorter);
}

/* The passes of a page and of its video: a texel, or the BT.709 matrix of three planes' texels,
 * through a colour matrix and an opacity, all of uniforms. With a matrix of 0 and 1 the matrix is
 * gone, and what the pack stores is bit for bit what the whole program gives. */
static void colour_matrix_of_0_and_1(unsigned *seed)
{
    enum { MATRIX = 0, YUV = 16, OPACITY = 28 };
    static const float yuv[12] = {1.16438356f,  1.16438356f,  1.16438356f, 0.0f,
                                  -0.21324861f, 2.11240179f,  1.79274107f, -0.53290933f,
                                  0.0f,         -0.97294508f, 0.30148267f, -1.13340222f};
    static const struct {
        const char *name;
        uint16_t one; /* bit 4 column + row of the matrix: 1.0, else +0.0 */
        bool video, opacity;
        uint8_t instructions;
    } forms[] = {
        {"identity", 0x8421, false, false, 1},
        {"red and blue", 0x8124, false, false, 6},
        {"turned", 0x1248, false, false, 6},
        {"red alone", 0x000f, false, false, 3},
        {"identity, opacity", 0x8421, false, true, 1},
        {"red and blue, opacity", 0x8124, false, true, 10},
        {"video", 0x8421, true, false, 15},
        {"video, opacity", 0x8421, true, true, 20},
    };
    const struct sgx535_fs_epilogue_key ek = {.colormask = 15};
    static struct sgx535_fs_variant plain, folded;
    for (unsigned f = 0; f < sizeof(forms) / sizeof(forms[0]); f++) {
        struct builder b = {.n = 0};
        struct sgx535_fs_key k;
        uint16_t y, u, v, colour[4], out[4];
        float cb[64] = {0};
        zero_reads(&b, &k, &y, &u, &v);
        if (forms[f].video) {
            for (unsigned c = 0; c < 3; c++) {
                uint16_t sum =
                    op2(&b, SGX535_FS_MUL, y,
                        add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(YUV + c))));
                sum = add(
                    &b,
                    I(.op = SGX535_FS_MAD,
                      .src = {add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(YUV + 3 + c))),
                              u, sum}));
                sum = add(
                    &b,
                    I(.op = SGX535_FS_MAD,
                      .src = {v,
                              add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(YUV + 6 + c))),
                              sum}));
                colour[c] =
                    op2(&b, SGX535_FS_ADD, sum,
                        add(&b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(YUV + 9 + c))));
            }
            colour[3] = 0xffffu; /* 1.0 */
        } else {
            for (unsigned c = 0; c < 4; c++)
                colour[c] =
                    add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)c, .src = {b.ir[y].src[0]}));
        }
        for (unsigned row = 0; row < 4; row++) {
            for (unsigned col = 0; col < 4; col++) {
                const uint16_t m = add(
                    &b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(MATRIX + 4 * col + row)));
                out[row] = !col ? op2(&b, SGX535_FS_MUL, m, colour[col])
                           : colour[col] == 0xffffu
                               ? op2(&b, SGX535_FS_ADD, out[row], m)
                               : add(&b, I(.op = SGX535_FS_MAD, .src = {m, colour[col], out[row]}));
            }
        }
        for (unsigned c = 0; forms[f].opacity && c < 4; c++)
            out[c] = op2(&b, SGX535_FS_MUL, out[c],
                         add(&b, I(.op = SGX535_FS_UNIFORM, .index = OPACITY)));
        outputs(&b, out[0], out[1], out[2], out[3]);
        for (unsigned m = 0; m < 16; m++)
            cb[MATRIX + m] = (float)(forms[f].one >> m & 1u);
        memcpy(&cb[YUV], yuv, sizeof(yuv));
        cb[OPACITY] = 0.375f;
        CHECK(sgx535_fs_compile(b.ir, b.n, &k, &body) == SGX535_FS_OK &&
              sgx535_fs_link(&body, &ek, &plain) == SGX535_FS_OK);
        /* the matrices' dwords; not the opacity, which every channel has */
        CHECK(product_keys(&b, cb, &k) == (forms[f].video ? 28u : 16u));
        if (forms[f].opacity) {
            struct sgx535_fs_instruction *ir = calloc(b.n, sizeof(*ir));
            uint8_t channels;
            sgx535_fs_fold_products(b.ir, b.n, k.zero_uniforms, k.one_uniforms, ir);
            k.unorm_uniform = (uint16_t)(sgx535_fs_color_uniform(ir, b.n, &channels, NULL) + 1);
            k.unorm_channels = k.unorm_uniform ? channels : 0u;
            free(ir);
        }
        CHECK(sgx535_fs_compile(b.ir, b.n, &k, &body) == SGX535_FS_OK &&
              sgx535_fs_link(&body, &ek, &folded) == SGX535_FS_OK);
        CHECK(folded.instruction_count == forms[f].instructions);
        if (!dump)
            printf("colour matrix, %s: %u -> %u instructions\n", forms[f].name,
                   plain.instruction_count, folded.instruction_count);
        for (unsigned r = 0; r < 4096; r++) {
            uint32_t want[4], got[4];
            const uint32_t pa0 = rnd32(seed), pa1 = rnd32(seed);
            CHECK(zero_run(&plain, cb, pa0, pa1, want) && zero_run(&folded, cb, pa0, pa1, got));
            /* a texel times an opacity alone is a byte form, a step off as anywhere */
            for (unsigned c = 0; c < 32; c += 8)
                CHECK(abs((int)(want[0] >> c & 255u) - (int)(got[0] >> c & 255u)) <=
                      (folded.instruction_count == 1u && forms[f].opacity));
        }
    }
}

/* Two taps of a kernel, a texel times its weight and both added up: a weight of 0 takes its tap's
 * read along. One texel times one uniform is an opacity, whose 0 and 1 are not named. */
static void kernel_taps_of_0(unsigned *seed)
{
    static const float weights[][2] = {{0.0f, 0.5f}, {0.5f, 0.0f}, {0.0f, 1.0f}, {1.0f, 0.0f}};
    const struct sgx535_fs_epilogue_key ek = {.colormask = 15};
    static struct sgx535_fs_variant plain, folded;
    for (unsigned added = 0; added < 3; added++) { /* no sum, a MAD, an ADD */
        struct builder b = {.n = 0};
        struct sgx535_fs_key k;
        uint16_t texel[3], weight[2], out[4];
        zero_reads(&b, &k, &texel[0], &texel[1], &texel[2]);
        for (uint16_t d = 0; d < 2; d++)
            weight[d] = add(&b, I(.op = SGX535_FS_UNIFORM, .index = d));
        for (unsigned c = 0; c < 4; c++) {
            uint16_t tap[2];
            for (unsigned s = 0; s < 2; s++)
                tap[s] = add(&b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)c,
                                   .src = {b.ir[texel[s]].src[0]}));
            out[c] = op2(&b, SGX535_FS_MUL, tap[0], weight[0]);
            if (added == 1)
                out[c] = add(&b, I(.op = SGX535_FS_MAD, .src = {tap[1], weight[1], out[c]}));
            else if (added)
                out[c] = op2(&b, SGX535_FS_ADD, out[c], op2(&b, SGX535_FS_MUL, tap[1], weight[1]));
        }
        outputs(&b, out[0], out[1], out[2], out[3]);
        CHECK(sgx535_fs_compile(b.ir, b.n, &k, &body) == SGX535_FS_OK &&
              sgx535_fs_link(&body, &ek, &plain) == SGX535_FS_OK);
        for (unsigned w = 0; w < sizeof(weights) / sizeof(weights[0]); w++) {
            CHECK(product_keys(&b, weights[w], &k) == (added ? 2u : 0u));
            if (!added)
                continue;
            CHECK(sgx535_fs_compile(b.ir, b.n, &k, &body) == SGX535_FS_OK &&
                  sgx535_fs_link(&body, &ek, &folded) == SGX535_FS_OK);
            CHECK(folded.instruction_count < plain.instruction_count &&
                  folded.iteration_count == 1u && plain.iteration_count == 2u);
            for (unsigned r = 0; r < 4096; r++) {
                uint32_t want[4], got[4];
                const uint32_t pa0 = rnd32(seed), pa1 = rnd32(seed);
                CHECK(zero_run(&plain, weights[w], pa0, pa1, want) &&
                      zero_run(&folded, weights[w], pa0, pa1, got) &&
                      !memcmp(want, got, sizeof(want)));
            }
        }
    }
}

/* The F16x2 colour matrix (fs_emit.c color_matrix_f16, key color_matrix_f16). */
/* A linked variant's census: unpckf16u8, fmad16, pcku8f16, F32 fmad and the rest. */
struct f16_census {
    unsigned unpack16, fmad16, pack16, fmad32, other;
};
static struct f16_census f16_count(const struct sgx535_fs_variant *v)
{
    struct f16_census n = {0};
    for (uint32_t i = 0; i < v->instruction_count; i++) {
        const uint32_t w1 = v->words[2u * i + 1u], op = w1 >> 27, srcf = w1 >> 9 & 7u,
                       dstf = w1 >> 6 & 7u, op2 = w1 >> 9 & 3u;
        if (op == 8u && srcf == 0u && dstf == 5u)
            n.unpack16++;
        else if (op == 8u && srcf == 5u && dstf == 0u)
            n.pack16++;
        else if (op == 6u && op2 == 0u)
            n.fmad16++;
        else if (op == 0u && op2 == 0u)
            n.fmad32++;
        else
            n.other++;
    }
    return n;
}
/* The sweep: chroma pairs (U, V) on a 64 x 64 grid with both ends, each with every luma byte, as
 * frames of 192 quads (a chroma pair and four lumas a quad), NV12 or packed 4:2:2 (where a U8X4
 * read's four bytes all differ). */
enum { F16_PAIRS = 4096u, F16_FILLS = (F16_PAIRS + 191u) / 192u * 64u };
static uint32_t f16_bytes[2][F16_FILLS][192][4];
static void f16_fill(struct video_image *image, unsigned fill, bool nv12)
{
    const unsigned set = fill / 64u, phase = fill % 64u;
    *image = (struct video_image){.planar = nv12, .nv12 = nv12};
    for (unsigned q = 0; q < 192u; q++) {
        const unsigned qx = q % 24u, qy = q / 24u, pair = (set * 192u + q) % F16_PAIRS;
        image->cb[2u * qy][qx] = image->cb[2u * qy + 1u][qx] = (uint8_t)((pair >> 6) * 255u / 63u);
        image->cr[2u * qy][qx] = image->cr[2u * qy + 1u][qx] = (uint8_t)((pair & 63u) * 255u / 63u);
        for (unsigned p = 0; p < 4; p++)
            image->y[2u * qy + (p >> 1)][2u * qx + (p & 1u)] = (uint8_t)(phase * 4u + p);
    }
}
/* IR compiled under KEY and EK and run over every STEP-th frame of the sweep (every varying the
 * pixel's centre; a STEP coprime with 64 still reaches every luma) into f16_bytes[SLOT]; its
 * census and length. */
static bool f16_sweep(const struct sgx535_fs_instruction *ir, uint32_t n,
                      const struct sgx535_fs_key *key, const struct sgx535_fs_epilogue_key *ek,
                      const uint32_t *uniform, bool nv12, unsigned step, unsigned slot,
                      struct f16_census *census, uint32_t *count)
{
    static struct video_image image;
    if (sgx535_fs_compile(ir, n, key, &body) != SGX535_FS_OK ||
        sgx535_fs_link(&body, ek, &variant) != SGX535_FS_OK)
        return false;
    *census = f16_count(&variant);
    *count = variant.instruction_count;
    texture_key = key;
    video_sampling = &image;
    for (unsigned fill = 0; fill < F16_FILLS; fill += step) {
        f16_fill(&image, fill, nv12);
        for (unsigned q = 0; q < 192u; q++) {
            struct inputs in = {0};
            struct sgx535_sim sim;
            if (uniform)
                memcpy(in.uniform, uniform, sizeof(in.uniform));
            for (unsigned p = 0; p < 4; p++)
                for (unsigned v = 0; v < 2; v++) {
                    in.varying[p][v][0] =
                        ((float)(2u * (q % 24u) + (p & 1u)) + 0.5f) / (float)VIDEO_W;
                    in.varying[p][v][1] =
                        ((float)(2u * (q / 24u) + (p >> 1)) + 0.5f) / (float)VIDEO_H;
                }
            load(&sim, key, &in);
            if (!sgx535_sim_run(&sim, variant.words, variant.instruction_count))
                return false;
            for (unsigned p = 0; p < 4; p++)
                f16_bytes[slot][fill][q][p] = sim.pixel[p].o[0];
        }
    }
    video_sampling = NULL;
    return true;
}
/* The largest per-channel byte difference of the two sweeps of every STEP-th frame; the fraction
 * of equal bytes. */
static unsigned f16_compare(unsigned step, double *exact)
{
    unsigned worst = 0;
    unsigned long same = 0, all = 0;
    for (unsigned fill = 0; fill < F16_FILLS; fill += step)
        for (unsigned q = 0; q < 192u; q++)
            for (unsigned p = 0; p < 4; p++)
                for (unsigned c = 0; c < 32u; c += 8u) {
                    const int a = (int)(f16_bytes[0][fill][q][p] >> c & 0xffu),
                              b = (int)(f16_bytes[1][fill][q][p] >> c & 0xffu);
                    const unsigned d = (unsigned)abs(a - b);
                    worst = d > worst ? d : worst;
                    same += d == 0;
                    all++;
                }
    *exact = (double)same / (double)all;
    return worst;
}
/* The key's color_matrix_f16 as poulsback_fragment.c sets it for IR and the constant buffer. */
static uint8_t f16_key(const struct sgx535_fs_instruction *ir, uint32_t n, const uint32_t *uniform)
{
    struct sgx535_fs_color_matrix m;
    return sgx535_fs_color_matrix(ir, n, &m) && sgx535_fs_color_matrix_f16(&m, uniform, 64u);
}
/* Compile IR in F32 and, under the key the gate gives, in F16x2; both swept (every STEP-th
 * frame): F16 within one byte of F32 everywhere. */
static void f16_against_f32(const char *name, const struct sgx535_fs_instruction *ir, uint32_t n,
                            struct sgx535_fs_key key, const struct sgx535_fs_epilogue_key *ek,
                            const uint32_t *uniform, bool nv12, unsigned step, uint32_t want32,
                            uint32_t want16)
{
    struct f16_census c32, c16;
    uint32_t n32 = 0, n16 = 0;
    double exact = 0.0;
    CHECK(f16_sweep(ir, n, &key, ek, uniform, nv12, step, 0, &c32, &n32) && c32.fmad16 == 0u);
    key.color_matrix_f16 = f16_key(ir, n, uniform);
    CHECK(key.color_matrix_f16 && f16_sweep(ir, n, &key, ek, uniform, nv12, step, 1, &c16, &n16) &&
          body.color_form == SGX535_FS_COLOR_F16 && c16.fmad32 == 0u && c16.other == 0u &&
          c16.pack16 == 2u);
    CHECK((!want32 || n32 == want32) && (!want16 || n16 == want16) && n16 < n32);
    const unsigned worst = f16_compare(step, &exact);
    CHECK(worst <= 1u);
    if (!dump)
        printf("f16 %s: F32 %u -> F16 %u (%u unpckf16u8, %u fmad16, %u pcku8f16), max %u byte "
               "from F32, %.2f%% equal (1/%u of the sweep)\n",
               name, n32, n16, c16.unpack16, c16.fmad16, c16.pack16, worst, 100.0 * exact, step);
}
/* R, G, B = Y m[c][0] + U m[c][1] + V m[c][2] + m[c][3] over NV12 reads at TC0 (sampler 0 U8,
 * 1 U88), as GLSL lowers it: each coefficient a uniform at dword at[c][k] (into UNIFORM) or, with
 * AT NULL, a literal; a zero coefficient keeps its MAD. */
static uint32_t f16_matrix_ir(struct builder *b, const float m[3][4], const uint8_t (*at)[4],
                              uint32_t *uniform)
{
    b->n = 0;
    const uint16_t s = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0)),
                   t = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1)),
                   luma = add(b, I(.op = SGX535_FS_TEX, .index = 0, .dim = 2, .src = {s, t})),
                   chroma = add(b, I(.op = SGX535_FS_TEX, .index = 1, .dim = 2, .src = {s, t}));
    const uint16_t in[3] = {add(b, I(.op = SGX535_FS_TEXC, .comp = 0, .src = {luma})),
                            add(b, I(.op = SGX535_FS_TEXC, .comp = 0, .src = {chroma})),
                            add(b, I(.op = SGX535_FS_TEXC, .comp = 1, .src = {chroma}))};
    uint16_t rgb[3];
    for (unsigned c = 0; c < 3; c++) {
        uint16_t k[4];
        for (unsigned j = 0; j < 4; j++) {
            if (at) {
                k[j] = add(b, I(.op = SGX535_FS_UNIFORM, .index = at[c][j]));
                uniform[at[c][j]] = sgx535_sim_bits(m[c][j]);
            } else
                k[j] = add(b, I(.op = SGX535_FS_CONST, .imm = sgx535_sim_bits(m[c][j])));
        }
        uint16_t sum = add(b, I(.op = SGX535_FS_MAD, .src = {in[1], k[1], k[3]}));
        sum = add(b, I(.op = SGX535_FS_MAD, .src = {in[0], k[0], sum}));
        rgb[c] = add(b, I(.op = SGX535_FS_MAD, .src = {in[2], k[2], sum}));
    }
    outputs(b, rgb[0], rgb[1], rgb[2], constf(b, 1.0f));
    return b->n;
}
/* A program's colour form and length do not depend on where in the IR it stands: behind so many
 * unread constants that each of its instructions once is the 255th or the 256th. */
static void color_forms_anywhere(void)
{
    static const float m[3][4] = {{1.1643836f, 0.0512f, 1.7927411f, -0.9973f},
                                  {1.1643836f, -0.2132486f, -0.5329093f, 0.3014827f},
                                  {1.1643836f, 2.1124018f, -0.0731f, -1.1001f}};
    enum { MATRIX = 1 + BLENDS };
    for (unsigned form = 0; form <= MATRIX; form++) {
        static struct builder b;
        uint32_t uniform[64], n;
        struct sgx535_fs_key key = texenv_key(COLOUR_PACKED);
        b.n = 0;
        if (form == MATRIX) {
            n = f16_matrix_ir(&b, m, NULL, uniform);
            memset(&key, 0, sizeof(key));
            key.varying[0] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 2, 0};
            key.sampler[0].result = SGX535_FS_RESULT_U8;
            key.sampler[1].result = SGX535_FS_RESULT_U88;
            key.color_matrix_f16 = f16_key(b.ir, n, uniform);
            CHECK(key.color_matrix_f16);
        } else {
            texenv_fog = form ? FOG_LINEAR : -1, texenv_fog_blend = form ? form - 1u : BLEND_SUM;
            n = texenv_program(&b, ENV_MODULATE, false, !texenv_fog_blend, false, false);
            texenv_fog = -1, texenv_fog_blend = BLEND_SUM;
            if (form) {
                key.varying[3] = (struct sgx535_fs_varying){SGX535_FS_SMOOTH, 1, 0};
                key.unorm_fog = FOG_COLOUR + 1u;
            }
        }
        CHECK(sgx535_fs_compile(b.ir, n, &key, &body) == SGX535_FS_OK &&
              body.color_form != SGX535_FS_COLOR_FLOAT);
        const uint8_t color_form = body.color_form;
        const uint32_t instructions = body.instruction_count;
        for (uint32_t before = 256u - n; before <= 256u; before++) {
            static struct sgx535_fs_instruction ir[SGX535_FS_MAX_INSTRUCTIONS];
            for (uint32_t i = 0; i < before; i++)
                ir[i] = I(.op = SGX535_FS_CONST, .imm = i);
            for (uint32_t i = 0; i < n; i++) {
                ir[before + i] = b.ir[i];
                for (unsigned j = 0; j < sgx535_fs_sources(&b.ir[i]); j++)
                    ir[before + i].src[j] = (uint16_t)(b.ir[i].src[j] + before);
            }
            CHECK(sgx535_fs_compile(ir, before + n, &key, &body) == SGX535_FS_OK &&
                  body.color_form == color_form && body.instruction_count == instructions);
        }
    }
}
static void color_matrix_f16(void)
{
    static struct sgx535_render_ir ir;
    static struct builder b;
    /* sgx535_render.c's NV12 program (literals; R has no U term, B no V term): 12 -> 10, five
     * FMAD16 two rows at a time: the whole sweep for the BT.601 ARGB words a Dell ran,
     * every 5th frame for BT.709's, every 9th for mpv's pass, every 17th for the other forms
     * (the strict suite's time cap; steps coprime with 64 reach every luma, and every byte of
     * every form is the precision model's) */
    for (unsigned matrix = 0; matrix < 2; matrix++)
        for (unsigned opaque = 0; opaque < 2; opaque++) {
            const struct sgx535_render_key key = {.op = SGX535_RENDER_SRC,
                                                  .source = SGX535_RENDER_YUV_NV12,
                                                  .source_repeat = SGX535_RENDER_PAD,
                                                  .target_opaque = (uint8_t)opaque,
                                                  .matrix = (uint8_t)matrix};
            char name[64];
            snprintf(name, sizeof(name), "render NV12 %s %s", matrix ? "BT.709" : "BT.601",
                     opaque ? "RGB8" : "ARGB");
            CHECK(sgx535_render_ir(&key, &ir) == SGX535_FS_OK);
            const struct sgx535_fs_epilogue_key epilogue = render_epilogue(&key);
            f16_against_f32(name, ir.instruction, ir.count, ir.key, &epilogue, NULL, true,
                            opaque   ? 17u
                            : matrix ? 5u
                                     : 1u,
                            12u, 10u);
            const struct f16_census c = f16_count(&variant);
            CHECK(c.unpack16 == 3u && c.fmad16 == 5u);
            for (unsigned i = 0; i < 10u; i++) /* .skipinv: no gradient in the program */
                CHECK(variant.words[2u * i + 1u] >> 23 & 1u);
        }
    /* GLSL-shaped matrices: dense uniforms in an unusual order, dense literals, literals whose
     * zeros stay in the IR; mpv's uniforms (column-major, then the offset) with and without
     * their 0 and 1 in the key, its reads NV12 or U8X4 dwords */
    const struct sgx535_render_key nv12 = {.op = SGX535_RENDER_SRC,
                                           .source = SGX535_RENDER_YUV_NV12,
                                           .source_repeat = SGX535_RENDER_PAD,
                                           .matrix = 1};
    CHECK(sgx535_render_ir(&nv12, &ir) == SGX535_FS_OK);
    const struct sgx535_fs_epilogue_key argb = render_epilogue(&nv12);
    static const float dense[3][4] = {{1.1643836f, 0.0512f, 1.7927411f, -0.9973f},
                                      {1.1643836f, -0.2132486f, -0.5329093f, 0.3014827f},
                                      {1.1643836f, 2.1124018f, -0.0731f, -1.1001f}};
    static const float sparse[3][4] = {{1.1643836f, 0.0f, 1.7927411f, -0.9729451f},
                                       {1.1643836f, -0.2132486f, -0.5329093f, 0.3014827f},
                                       {1.1643836f, 2.1124018f, 0.0f, -1.1334022f}};
    static const uint8_t order[3][4] = {{11, 2, 7, 0}, {5, 9, 1, 3}, {8, 4, 10, 6}},
                         mpv[3][4] = {{0, 3, 6, 9}, {1, 4, 7, 10}, {2, 5, 8, 11}};
    const struct {
        const char *name;
        const float (*m)[4];
        const uint8_t (*at)[4];
        uint32_t want16;
    } forms[] = {
        {"dense uniforms", dense, order, 11u},
        {"dense literals", dense, NULL, 11u},
        {"sparse literals", sparse, NULL, 10u},
        {"mpv uniforms", sparse, mpv, 11u},
    };
    for (unsigned f = 0; f < sizeof(forms) / sizeof(forms[0]); f++) {
        uint32_t uniform[64] = {0};
        const uint32_t n = f16_matrix_ir(&b, forms[f].m, forms[f].at, uniform);
        f16_against_f32(forms[f].name, b.ir, n, ir.key, &argb, uniform, true, 17u, 0u,
                        forms[f].want16);
    }
    for (unsigned packed = 0; packed < 3; packed++) {
        /* lever 2's split reads and A's zero fold first: 12 -> 10; the third pass reads U and V
         * through a swizzle (G and A: the packed texel's bytes 1 and 3) */
        static const float bt709[12] = {1.16438356f,  1.16438356f,  1.16438356f, 0.0f,
                                        -0.21324861f, 2.11240179f,  1.79274107f, -0.53290933f,
                                        0.0f,         -0.97294508f, 0.30148267f, -1.13340222f};
        uint32_t uniform[64] = {0};
        struct sgx535_fs_key k;
        uint16_t y, u, v, m[12], rgb[3];
        b.n = 0;
        zero_reads(&b, &k, &y, &u, &v);
        if (!packed)
            k.sampler[0].result = SGX535_FS_RESULT_U8, k.sampler[1].result = SGX535_FS_RESULT_U88;
        if (packed == 2) {
            k.sampler[1].swizzle[0] = SGX535_FS_SWIZZLE_G;
            k.sampler[1].swizzle[1] = SGX535_FS_SWIZZLE_A;
        }
        for (uint16_t d = 0; d < 12; d++) {
            m[d] = add(&b, I(.op = SGX535_FS_UNIFORM, .index = d));
            memcpy(&uniform[d], &bt709[d], 4);
        }
        for (unsigned c = 0; c < 3; c++) {
            const uint16_t a0 = add(&b, I(.op = SGX535_FS_MAD, .src = {u, m[3 + c], m[9 + c]})),
                           a1 = add(&b, I(.op = SGX535_FS_MAD, .src = {y, m[c], a0}));
            rgb[c] = add(&b, I(.op = SGX535_FS_MAD, .src = {v, m[6 + c], a1}));
        }
        outputs(&b, rgb[0], rgb[1], rgb[2], constf(&b, 1.0f));
        product_keys(&b, bt709, &k);
        f16_against_f32(packed == 2 ? "mpv NV12 pass, swizzled U8X4 reads"
                        : packed    ? "mpv NV12 pass, U8X4 reads"
                                    : "mpv NV12 pass",
                        b.ir, b.n, k, &argb, uniform, !packed, packed ? 17u : 9u, 12u, 10u);
        if (packed == 2) {
            /* a ONE swizzle on a matrix channel is no texel byte: the key's program stays F32 */
            k.color_matrix_f16 = f16_key(b.ir, b.n, uniform);
            k.sampler[1].swizzle[1] = SGX535_FS_SWIZZLE_ONE;
            CHECK(k.color_matrix_f16 && sgx535_fs_compile(b.ir, b.n, &k, &body) == SGX535_FS_OK &&
                  body.color_form != SGX535_FS_COLOR_F16);
        }
    }

    /* the bound: BT.601/709 pass (channels in the order the rows name them: V first); the same
     * matrix scaled up, a non-finite or missing uniform, a large alpha do not */
    struct sgx535_fs_color_matrix cm;
    uint32_t uniform[64] = {0};
    const uint32_t n = f16_matrix_ir(&b, sparse, mpv, uniform);
    CHECK(sgx535_fs_color_matrix(b.ir, n, &cm) && cm.uniform == 0x0fffu && cm.term[0][0] == 6u &&
          cm.term[2][3] == 11u && cm.term[3][3] == 0x3f800000u);
    CHECK(sgx535_fs_color_matrix_f16(&cm, uniform, 64u) &&
          !sgx535_fs_color_matrix_f16(&cm, uniform, 11u) &&
          !sgx535_fs_color_matrix_f16(&cm, NULL, 0u));
    for (unsigned d = 0; d < 12; d++) {
        float x;
        memcpy(&x, &uniform[d], 4);
        x *= 2.0f;
        memcpy(&uniform[d], &x, 4);
    }
    CHECK(!sgx535_fs_color_matrix_f16(&cm, uniform, 64u));
    f16_matrix_ir(&b, sparse, mpv, uniform);
    uniform[4] = 0x7f800000u;
    CHECK(!sgx535_fs_color_matrix_f16(&cm, uniform, 64u));
    uniform[4] = 0x7fc00000u;
    CHECK(!sgx535_fs_color_matrix_f16(&cm, uniform, 64u));
    f16_matrix_ir(&b, sparse, mpv, uniform);
    cm.term[3][3] = 0x40400000u; /* alpha 3.0 */
    CHECK(!sgx535_fs_color_matrix_f16(&cm, uniform, 64u));
    /* refusals: float chroma (RGBA16F, RGBA32F) and a key without the bit keep F32; a fourth
     * channel, a channel term twice in a row, a modifier, a non-affine op are no matrix */
    CHECK(sgx535_render_ir(&nv12, &ir) == SGX535_FS_OK);
    for (unsigned form = 0; form < 3; form++) {
        struct sgx535_fs_key key = ir.key;
        if (form < 2)
            key.sampler[1].result = form ? SGX535_FS_RESULT_F32X4 : SGX535_FS_RESULT_F16X4;
        key.color_matrix_f16 = form < 2;
        CHECK(sgx535_fs_compile(ir.instruction, ir.count, &key, &body) == SGX535_FS_OK &&
              body.color_form != SGX535_FS_COLOR_F16);
    }
    /* B's OUTPUT (the third of four at the end) reads B's last MAD, V x k + (Y x k + ...) */
    for (unsigned c = 0; c < 4; c++) {
        const uint32_t base = f16_matrix_ir(&b, sparse, NULL, uniform);
        const uint16_t mad = b.ir[base - 2u].src[0], v = b.ir[mad].src[0],
                       y = b.ir[b.ir[mad].src[2]].src[0];
        CHECK(c || sgx535_fs_color_matrix(b.ir, base, &cm));
        if (c == 0) { /* + A of the chroma read: a fourth channel */
            const uint16_t a = add(&b, I(.op = SGX535_FS_TEXC, .comp = 3, .src = {b.ir[v].src[0]}));
            b.ir[base - 2u].src[0] =
                add(&b, I(.op = SGX535_FS_MAD, .src = {a, constf(&b, 0.5f), mad}));
        } else if (c == 1) /* Y twice */
            b.ir[base - 2u].src[0] =
                add(&b, I(.op = SGX535_FS_MAD, .src = {y, constf(&b, 0.5f), mad}));
        else if (c == 2) /* -k */
            b.ir[mad].mod[1] = SGX535_USE_NEG;
        else
            b.ir[base - 2u].src[0] = add(&b, I(.op = SGX535_FS_RCP, .src = {mad}));
        CHECK(!sgx535_fs_color_matrix(b.ir, b.n, &cm));
    }
    if (!dump)
        printf("f16 bound and refusals: scaled, non-finite, missing, alpha 3, float chroma, four "
               "channels, a repeated channel, modifiers, RCP, a ONE swizzle\n");
}

/* The gradient of a texel that USE filters or borders, in a program that spills: 68 values live
 * across the read, whose coordinates are two of them. The filter, what it keeps in memory and what
 * comes back run in the invalid pixels up to the last gradient. */
static void gradients_in_a_spill(unsigned *seed)
{
    static const struct {
        const char *name;
        struct sgx535_fs_sampler form;
    } reads[] = {
        {"filtered", {.linear = 1}},
        {"filtered halves", {.linear = 1, .result = SGX535_FS_RESULT_F16X4}},
        {"bordered", {.wrap = {SGX535_FS_WRAP_BORDER, SGX535_FS_WRAP_BORDER}}},
        {"filtered and bordered",
         {.linear = 1, .wrap = {SGX535_FS_WRAP_BORDER, SGX535_FS_WRAP_MIRRORED}}},
        {"filtered comparison", {.linear = 1, .result = SGX535_FS_RESULT_D24S8, .compare = 4}},
    };
    struct builder *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned r = 0; r < sizeof(reads) / sizeof(*reads); r++)
        for (unsigned comp = SGX535_FS_TEX_IMPLICIT; comp <= SGX535_FS_TEX_LOD; comp++) {
            struct sgx535_fs_key key = key4();
            uint16_t v[68], x, sum, tex, texel, dx, dy;
            uint32_t at = 0, last = 0;
            char name[64];
            key.sampler[2] = reads[r].form;
            b->n = 0;
            x = v[0] = add(b, I(.op = SGX535_FS_INPUT, .index = 1));
            for (unsigned k = 1; k < 68; k++)
                v[k] = op2(b, SGX535_FS_ADD, v[k - 1], x);
            tex = add(b, I(.op = SGX535_FS_TEX, .index = 2, .dim = 2, .comp = (uint8_t)comp,
                           .imm = reads[r].form.compare != 0, .src = {v[1], v[2], v[0], v[0]}));
            texel = add(b, I(.op = SGX535_FS_TEXC, .src = {tex}));
            sum = v[67];
            for (unsigned k = 67; k-- > 0;)
                sum = op2(b, SGX535_FS_ADD, sum, v[k]);
            sum = op2(b, SGX535_FS_MUL, sum, constf(b, 1.0f / 4096.0f));
            dx = op1(b, SGX535_FS_DDX, op2(b, SGX535_FS_ADD, texel, sum));
            dy = op1(b, SGX535_FS_DDY, texel);
            outputs(b, dx, dy, texel, sum);
            snprintf(name, sizeof(name), "gradient of a %s texel in a spill, %u", reads[r].name,
                     comp);
            CHECK(run(name, b->ir, b->n, &key, 32, seed));
            CHECK(body.uses_derivatives && printed(&body, "stld", NULL, NULL) >= 4u &&
                  printed(&body, "ldld", NULL, NULL) >= 4u);
            static const char *const quad[] = {"smp", "fdsx", "fdsy"};
            for (unsigned k = 0; k < 3; k++)
                if (printed(&body, quad[k], NULL, &at) && at > last)
                    last = at;
            for (uint32_t k = 0; k < last; k++)
                CHECK(!(body.words[2u * k + 1u] >> 23 & 1u));
        }
    free(b);
}

/* Temporaries by spill: a straight program with 80 values live at once (a chain of sums
 * of an input, then their sum in reverse order) needs more than the 64 temporaries. Its values
 * move to the instance's local area until it fits, and it computes what the interpreter does. So
 * does a quad program: the derivatives (1) and the coordinates of an implicit read (2) are of
 * spilled values, which every pixel of the quad has to load from its own area
 * (fragment.md#local-memory). A colour that is such a read's own bytes (3) is tried in bytes first.
 * Where that try runs out of temporaries the F32 body does too, and says where values have to move:
 * the program that comes of it is the same under a key that swaps R and B. An access is two
 * instructions and no SA word. */
static void temps_spill(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    uint16_t v[200], x, sum;
    uint32_t first, last;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned quad = 0; quad < 4; quad++) {
        b->n = 0;
        x = v[0] = add(b, I(.op = SGX535_FS_INPUT, .index = 1));
        for (unsigned k = 1; k < 80; k++)
            v[k] = op2(b, SGX535_FS_ADD, v[k - 1], x);
        sum = v[79];
        for (unsigned k = 79; k-- > 0;)
            sum = op2(b, SGX535_FS_ADD, sum, v[k]);
        sum = op2(b, SGX535_FS_MUL, sum, constf(b, 1.0f / 4096.0f));
        if (quad == 1)
            sum = op2(
                b, SGX535_FS_ADD, sum,
                op2(b, SGX535_FS_ADD, op1(b, SGX535_FS_DDX, v[1]), op1(b, SGX535_FS_DDY, v[2])));
        if (quad == 2)
            sum = op2(
                b, SGX535_FS_ADD, sum,
                add(b, I(.op = SGX535_FS_TEXC, .src = {add(b, I(.op = SGX535_FS_TEX, .index = 2,
                                                                .dim = 2, .src = {v[1], v[2]}))})));
        if (quad == 3) {
            const uint16_t tex =
                add(b, I(.op = SGX535_FS_TEX, .index = 2, .dim = 2, .src = {sum, v[2]}));
            uint16_t lane[4];
            for (unsigned c = 0; c < 4; c++)
                lane[c] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)c, .src = {tex}));
            outputs(b, lane[0], lane[1], lane[2], lane[3]);
        } else
            outputs(b, sum, sum, sum, sum);
        if (quad == 3) {
            /* the read's R in B and its B in R, which the key swaps: the program without either */
            static struct sgx535_fs_program by_key;
            struct sgx535_fs_key swapped = key;
            struct sgx535_fs_instruction *const red = &b->ir[b->n - 4], *const blue = red + 2;
            swapped.swap_rb = true;
            CHECK(red->index == SGX535_FS_COLOR_R && blue->index == SGX535_FS_COLOR_B);
            red->index = SGX535_FS_COLOR_B, blue->index = SGX535_FS_COLOR_R;
            CHECK(sgx535_fs_compile(b->ir, b->n, &swapped, &by_key) == SGX535_FS_OK);
            red->index = SGX535_FS_COLOR_R, blue->index = SGX535_FS_COLOR_B;
            CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
            CHECK(by_key.instruction_count == body.instruction_count &&
                  !memcmp(by_key.words, body.words, body.instruction_count * 8u) &&
                  !memcmp(by_key.color, body.color, sizeof(body.color)));
        }
        CHECK(run("temps spill", b->ir, b->n, &key, 32, seed));
        const uint32_t stores = printed(&body, "stld", &first, &last),
                       loads = printed(&body, "ldld", &first, &last);
        CHECK(stores >= 16u && stores <= 24u && loads >= stores &&
              body.uses_derivatives == (quad != 0));
        CHECK(body.constant_count <= 1u + 1u + 1u + 3u); /* sa0, 1/4096, the area, a texture */
        /* the sums, two instructions an access, a fence and a wait at most for each */
        CHECK(body.instruction_count <= 160u + 5u * (stores + loads) + 24u);
    }
    /* A MAD of three uniforms wants a scratch register beside its result: with one register free it
     * is short of temporaries, not of code. */
    for (unsigned live = 60; live <= 66; live++) {
        b->n = 0;
        x = add(b, I(.op = SGX535_FS_INPUT, .index = 1));
        for (unsigned k = 0; k < live; k++)
            v[k] = op2(b, SGX535_FS_ADD, x,
                       add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)(k & 7u))));
        sum =
            add(b, I(.op = SGX535_FS_MAD, .src = {add(b, I(.op = SGX535_FS_UNIFORM, .index = 0)),
                                                  add(b, I(.op = SGX535_FS_UNIFORM, .index = 1)),
                                                  add(b, I(.op = SGX535_FS_UNIFORM, .index = 2))}));
        for (unsigned k = 0; k < live; k++)
            sum = op2(b, SGX535_FS_ADD, sum, v[k]);
        outputs(b, sum, sum, sum, sum);
        CHECK(run("temps spill at a scratch register", b->ir, b->n, &key, 4, seed));
    }
    /* 200 values live at once take a few compiles, not one for each value that moves. */
    b->n = 0;
    x = v[0] = add(b, I(.op = SGX535_FS_INPUT, .index = 1));
    for (unsigned k = 1; k < 200; k++)
        v[k] = op2(b, SGX535_FS_ADD, v[k - 1], x);
    sum = v[199];
    for (unsigned k = 199; k-- > 0;)
        sum = op2(b, SGX535_FS_ADD, sum, v[k]);
    sum = op2(b, SGX535_FS_ADD, op2(b, SGX535_FS_MUL, sum, constf(b, 1.0f / 32768.0f)),
              op1(b, SGX535_FS_DDX, v[1]));
    outputs(b, sum, sum, sum, sum);
    sgx535_fs_spill_rounds = 0;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
    CHECK(printed(&body, "stld", &first, &last) >= 136u && sgx535_fs_spill_rounds <= 4u);
    /* Of 80 values, 40 are read once and 40 five times, those read once a little sooner. A load a
     * reader: the ones read once move. A value that one instruction reads twice is loaded once. */
    b->n = 0;
    x = v[0] = op2(b, SGX535_FS_MUL, add(b, I(.op = SGX535_FS_INPUT, .index = 1)),
                   constf(b, 1.0f / 1024.0f));
    for (unsigned k = 1; k < 80; k++)
        v[k] = op2(b, SGX535_FS_ADD, v[k - 1], x);
    sum = x;
    for (unsigned k = 0; k < 20; k++)
        sum = op2(b, SGX535_FS_ADD, sum,
                  add(b, I(.op = SGX535_FS_MAD, .src = {v[k], v[39 - k], v[k]})));
    const uint16_t once = sum;
    for (unsigned r = 0; r < 5; r++)
        for (unsigned k = 40; k < 80; k++)
            sum = op2(b, SGX535_FS_ADD, sum, v[k]);
    outputs(b, sum, once, sum, sum);
    CHECK(run("temps spill of values read once", b->ir, b->n, &key, 32, seed));
    CHECK(printed(&body, "ldld", &first, &last) <= 53u);
    free(b);
}

/* What spilling moves: only what each place is short of, and the values that cost less. */
static void spill_choice(unsigned *seed)
{
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    uint16_t v[60], w[40], x, sum;
    CHECK(b != NULL);
    if (!b)
        return;
    /* A read filtered in USE wants many temporaries beside 48 values. The 58 values after it have
     * room, and stay. */
    key.sampler[0] = (struct sgx535_fs_sampler){.result = SGX535_FS_RESULT_F32X4, .linear = 1};
    x = v[0] = op2(b, SGX535_FS_MUL, add(b, I(.op = SGX535_FS_INPUT, .index = 1)),
                   constf(b, 1.0f / 4096.0f));
    for (unsigned k = 1; k < 48; k++)
        v[k] = op2(b, SGX535_FS_ADD, v[k - 1], x);
    sum = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {v[1], v[2]}));
    sum = add(b, I(.op = SGX535_FS_TEXC, .src = {sum}));
    for (unsigned k = 0; k < 48; k++)
        sum = op2(b, SGX535_FS_ADD, sum, v[k]);
    v[0] = sum;
    for (unsigned k = 1; k < 58; k++)
        v[k] = op2(b, SGX535_FS_ADD, v[k - 1], x);
    for (unsigned k = 0; k < 58; k++)
        sum = op2(b, SGX535_FS_ADD, sum, v[k]);
    outputs(b, sum, sum, sum, sum);
    CHECK(run("temps spill at a filtered read", b->ir, b->n, &key, 16, seed));
    CHECK(printed(&body, "stld", NULL, NULL) <= 15u && printed(&body, "ldld", NULL, NULL) <= 29u);
    /* what the read takes is known after one compile of it alone, not after one for each value */
    sgx535_fs_spill_rounds = 0;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK &&
          sgx535_fs_spill_rounds <= 4u);
    /* Values that lie scattered leave the read no registers side by side: 26 rounds if each moved
     * one. */
    key.sampler[0].wrap[1] = SGX535_FS_WRAP_BORDER;
    b->n = 0;
    uint16_t far[68];
    x = far[0] = op2(b, SGX535_FS_MUL, add(b, I(.op = SGX535_FS_INPUT, .index = 1)),
                     constf(b, 1.0f / 4096.0f));
    for (unsigned k = 1; k < 68; k++)
        far[k] = op2(b, SGX535_FS_ADD, far[k - 1], far[k * 6u % k]);
    sum = x;
    for (unsigned k = 0; k < 68; k += 3)
        sum = op2(b, SGX535_FS_ADD, sum, far[k]);
    x = add(b, I(.op = SGX535_FS_TEX, .dim = 2, .src = {far[1], far[2]}));
    sum = op2(b, SGX535_FS_ADD, sum, add(b, I(.op = SGX535_FS_TEXC, .src = {x})));
    for (unsigned k = 0; k < 68; k++)
        sum = op2(b, SGX535_FS_ADD, sum, far[k * 6u % 68u]);
    outputs(b, sum, sum, sum, sum);
    sgx535_fs_spill_rounds = 0;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK &&
          sgx535_fs_spill_rounds <= 14u);
    /* 40 values read twice at the end, and beside them three times 40 values read once: one store
     * and two loads of the first free a register each time. */
    key = key4();
    b->n = 0;
    x = v[0] = op2(b, SGX535_FS_MUL, add(b, I(.op = SGX535_FS_INPUT, .index = 1)),
                   constf(b, 1.0f / 4096.0f));
    for (unsigned k = 1; k < 40; k++)
        v[k] = op2(b, SGX535_FS_ADD, v[k - 1], x);
    sum = x;
    for (unsigned time = 0; time < 3; time++) {
        for (unsigned k = 0; k < 40; k++)
            w[k] = op2(b, SGX535_FS_ADD, k ? w[k - 1] : sum, x);
        for (unsigned k = 0; k < 100; k++)
            sum = op2(b, SGX535_FS_ADD, sum, x);
        for (unsigned k = 0; k < 40; k++)
            sum = op2(b, SGX535_FS_ADD, sum, w[k]);
    }
    for (unsigned k = 0; k < 80; k++)
        sum = op2(b, SGX535_FS_ADD, sum, v[k % 40]);
    outputs(b, sum, sum, sum, sum);
    CHECK(run("temps spill of values read twice", b->ir, b->n, &key, 16, seed));
    CHECK(printed(&body, "stld", NULL, NULL) <= 19u && printed(&body, "ldld", NULL, NULL) <= 56u);
    free(b);
}

/* More literals than SA holds beside sa0 and an epilogue's words: those with the fewest readers are
 * made where they are read, one instruction a reader, and no more of them than have no room. Not
 * those of a loop, which would make them each round. 140 literals, the first ten read three times
 * and the others once, or twice before the loop: one of these is there twice, and one instruction
 * reads another twice. */
static void literals_in_temporaries(unsigned *seed)
{
    static const uint32_t wanted[] = {17, 18, 40};
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    uint16_t x, sum;
    CHECK(b != NULL);
    if (!b)
        return;
    for (unsigned flow = 0; flow < 3; flow++) { /* straight, in a branch, before a loop */
        b->n = 0;
        sum = x = add(b, I(.op = SGX535_FS_INPUT, .index = 1));
        add(b, I(.op = SGX535_FS_STORE, .src = {x}));
        add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {constf(b, 0.0f)}));
        if (flow == 1)
            add(b, I(.op = SGX535_FS_IF,
                     .src = {add(b, I(.op = SGX535_FS_UNIFORM, .index = 3, .comp = 2))}));
        for (unsigned k = 0; k < 140; k++) {
            const uint16_t value = constf(b, 2.0f + (float)k / 256.0f);
            sum = add(
                b, I(.op = SGX535_FS_MAD, .src = {sum, k == 12 ? value : constf(b, 1.0f), value}));
            for (unsigned again = 0; again < (k < 10 ? 2u : flow == 2); again++)
                sum = op2(b, SGX535_FS_MIN, sum,
                          k != 11 ? value : constf(b, 2.0f + (float)k / 256.0f));
        }
        sum = op2(b, SGX535_FS_MUL, sum, constf(b, 1.0f / 4096.0f));
        add(b, I(.op = SGX535_FS_STORE, .src = {sum}));
        if (flow == 1)
            add(b, I(.op = SGX535_FS_ENDIF));
        if (flow == 2) {
            add(b, I(.op = SGX535_FS_LOOP));
            const uint16_t i =
                op2(b, SGX535_FS_ADD, add(b, I(.op = SGX535_FS_LOAD, .index = 1)), constf(b, 1.0f));
            sum = add(b, I(.op = SGX535_FS_LOAD));
            for (unsigned k = 0; k < 3; k++)
                sum = op2(b, SGX535_FS_MUL, sum, constf(b, 0.5f + (float)k / 64.0f));
            add(b, I(.op = SGX535_FS_STORE, .src = {sum}));
            add(b, I(.op = SGX535_FS_STORE, .index = 1, .src = {i}));
            add(b, I(.op = SGX535_FS_IF, .src = {op2(b, SGX535_FS_SGE, i, constf(b, 2.0f))}));
            add(b, I(.op = SGX535_FS_BREAK));
            add(b, I(.op = SGX535_FS_ENDIF));
            add(b, I(.op = SGX535_FS_ENDLOOP));
        }
        sum = add(b, I(.op = SGX535_FS_LOAD));
        outputs(b, sum, x, sum, sum);
        CHECK(run("literals in temporaries", b->ir, b->n, &key, 16, seed));
        /* a further compile only for the word of the loop's cap, which the IR does not show */
        sgx535_fs_spill_rounds = 0;
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK &&
              sgx535_fs_spill_rounds == (flow == 2 ? 2u : 1u));
        /* the literals are 0x40000000 and up, a loop's from 0x3f000000 */
        CHECK(printed(&body, ", #0x40", NULL, NULL) == wanted[flow] &&
              !printed(&body, ", #0x3F", NULL, NULL));
        /* literal 12's first reader takes it twice, from one instruction */
        CHECK(printed(&body, ", #0x40030000", NULL, NULL) == (flow == 2 ? 2u : 1u));
        CHECK(body.constant_count == SGX535_FS_BODY_CONSTANTS);
    }
    /* as many uniforms leave no room for them: the first refusal, after one compile */
    b->n = 0;
    sum = constf(b, 2.5f);
    for (unsigned k = 0; k < SGX535_FS_MAX_CONSTANTS + 8u; k++)
        sum = op2(b, SGX535_FS_ADD, sum, add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)k)));
    outputs(b, sum, sum, sum, sum);
    sgx535_fs_spill_rounds = 0;
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_LIMIT && body.reason &&
          !strcmp(body.reason, "constants") && !sgx535_fs_spill_rounds);
    /* the first refusal, too, where values moved before the last one */
    uint16_t v[80];
    b->n = 0;
    sum = v[0] = add(b, I(.op = SGX535_FS_INPUT, .index = 1));
    for (unsigned k = 1; k < 80; k++)
        v[k] = op2(b, SGX535_FS_ADD, v[k - 1], v[0]);
    for (unsigned k = 80; k-- > 0;)
        sum = op2(b, SGX535_FS_ADD, sum, v[k]);
    for (unsigned k = 0; k < SGX535_FS_MAX_CONSTANTS; k++)
        sum = op2(b, SGX535_FS_ADD, sum, add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)k)));
    outputs(b, sum, sum, sum, sum);
    CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_ERR_LIMIT && body.reason &&
          !strcmp(body.reason, "temporaries") && sgx535_fs_spill_rounds);
    free(b);
}

/* A body whose 127 words fit has none left for an epilogue's. RESERVED moves as many of its literals
 * as leave that room, for the longest epilogue or for more, with a key that may fold products too.
 * A body that leaves it anyway stays as it is. */
static void reserved_constants(unsigned *seed)
{
    static const struct {
        uint8_t reserved;
        uint32_t literals, count;
    } row[] = {{0, 126, 127}, {2, 126, 123}, {32, 126, 93}, {SGX535_FS_BODY_CONSTANTS, 126, 1},
               {2, 122, 123}, {0, 122, 123}};
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_epilogue_key faces;
    struct sgx535_fs_key key = key4();
    CHECK(b != NULL);
    if (!b)
        return;
    stencil_pt_link(1, false, &faces);
    faces.two_face = 1;
    faces.rgb_src = faces.alpha_src = SGX535_FS_CONSTANT_COLOR;
    for (unsigned k = 0; k < 2u * sizeof(row) / sizeof(row[0]); k++) {
        const uint32_t literals = row[k / 2u].literals, count = row[k / 2u].count;
        b->n = 0;
        const uint16_t x = add(b, I(.op = SGX535_FS_INPUT, .index = 1));
        uint16_t sum = x;
        for (unsigned i = 0; i < literals; i++)
            sum = add(b, I(.op = SGX535_FS_MAD,
                           .src = {sum, x, constf(b, (257.0f + (float)i) / 1024.0f)}));
        outputs(b, sum, x, sum, sum);
        key.reserved = row[k / 2u].reserved;
        key.one_uniforms = k & 1u;
        CHECK(run("reserved constants", b->ir, b->n, &key, 4, seed));
        CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK);
        CHECK(body.constant_count == count);
        CHECK(printed(&body, ", #0x3E", NULL, NULL) + printed(&body, ", #0x3F", NULL, NULL) ==
              literals + 1u - count);
        if (count <= 123u)
            CHECK(sgx535_fs_link(&body, &faces, &variant) == SGX535_FS_OK &&
                  variant.constant_count == count + SGX535_FS_EPILOGUE_WORDS && variant.two_face);
        else
            CHECK(sgx535_fs_link(&body, &faces, &variant) == SGX535_FS_ERR_LIMIT &&
                  variant.reason && !strcmp(variant.reason, "constants for the epilogue"));
    }
    free(b);
}

/* A program that both spills and folds: R's product is made before 72 values that live at once and
 * read after them, so it moves to the local area, where no fold looks for it. Bit 1 of the key
 * stays G's uniform and does not become B's. */
static void spill_beside_zero_uniform(unsigned *seed)
{
    static const struct sgx535_fs_epilogue_key opaque = {.colormask = 15};
    struct builder *b = calloc(1, sizeof(*b));
    struct sgx535_fs_key key = key4();
    struct sgx535_fs_products products;
    uint16_t v[72], t[3], o[3], x, tex, sum;
    uint32_t first, last, whole = 0;
    CHECK(b != NULL);
    if (!b)
        return;
    tex = add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 0));
    tex = add(b, I(.op = SGX535_FS_TEX, .index = 0, .dim = 2,
                   .src = {tex, add(b, I(.op = SGX535_FS_INPUT, .index = 0, .comp = 1))}));
    for (unsigned c = 0; c < 3; c++)
        t[c] = add(b, I(.op = SGX535_FS_TEXC, .comp = (uint8_t)c, .src = {tex}));
    x = v[0] = add(b, I(.op = SGX535_FS_INPUT, .index = 1));
    for (unsigned c = 0; c < 3; c++) {
        o[c] =
            op2(b, SGX535_FS_MUL, t[c], add(b, I(.op = SGX535_FS_UNIFORM, .index = (uint16_t)c)));
        for (unsigned k = 1; !c && k < 72; k++)
            v[k] = op2(b, SGX535_FS_ADD, v[k - 1], x);
    }
    sum = v[71];
    for (unsigned k = 71; k-- > 0;)
        sum = op2(b, SGX535_FS_ADD, sum, v[k]);
    sum = op2(b, SGX535_FS_MUL, sum, constf(b, 1.0f / 8192.0f));
    for (unsigned c = 0; c < 3; c++)
        o[c] = op2(b, SGX535_FS_ADD, o[c], sum);
    outputs(b, o[0], o[1], o[2], sum);
    sgx535_fs_products(b->ir, b->n, &products);
    CHECK(products.count == 3u && products.dword[1] == 1u);
    for (unsigned r = 0; r < 16; r++) {
        struct inputs in;
        uint32_t pixel[2][4] = {{0}};
        memset(&in, 0, sizeof(in));
        for (unsigned p = 0; p < 4; p++)
            for (unsigned c = 0; c < 4; c++)
                in.varying[p][0][c] = in.varying[p][1][c] = (float)(rnd(seed) % 1000) / 1000.0f;
        in.uniform[0] = in.uniform[2] = sgx535_sim_bits(0.75f);
        in.height = 64.0f, in.ysign = 1.0f;
        for (unsigned zero = 0; zero < 2; zero++) {
            struct sgx535_sim sim;
            key.zero_uniforms = zero ? 2u : 0u, texture_key = &key;
            for (unsigned p = 0; p < 4; p++)
                local_instance[p] = p;
            memset(local_mem, 0, sizeof(local_mem));
            CHECK(sgx535_fs_compile(b->ir, b->n, &key, &body) == SGX535_FS_OK &&
                  printed(&body, "stld", &first, &last) > 0 &&
                  sgx535_fs_link(&body, &opaque, &variant) == SGX535_FS_OK);
            CHECK(!zero || body.instruction_count < whole); /* the fold is not lost either */
            whole = body.instruction_count;
            load(&sim, &key, &in);
            CHECK(run_variant(&sim));
            for (unsigned p = 0; p < 4; p++)
                pixel[zero][p] = sim.pixel[p].o[0];
        }
        CHECK(!memcmp(pixel[0], pixel[1], sizeof(pixel[0])));
    }
    free(b);
}

/* Several runs can share the suite: --part K/N is every Nth test from the Kth on, K from 0. A test
 * has the same random numbers in each. */
static unsigned part, parts = 1;
static bool in_part(unsigned *seed)
{
    static unsigned at;
    *seed = 1;
    return at++ % parts == part;
}
#define RUN(test)                                                                                  \
    do {                                                                                           \
        if (in_part(&seed))                                                                        \
            test;                                                                                  \
    } while (0)

int main(int argc, char **argv)
{
    unsigned seed;
    dump = argc == 2 && !strcmp(argv[1], "--dump");
    if (argc > 1 && !dump &&
        (argc != 3 || strcmp(argv[1], "--part") || sscanf(argv[2], "%u/%u", &part, &parts) != 2 ||
         part >= parts)) {
        fprintf(stderr, "usage: %s [--dump | --part K/N]\n", argv[0]);
        return 2;
    }
    RUN(long_fragment_branch());
    RUN(witness_fallbacks());
    RUN(alpha_one_leaves());
    RUN(fbo3d_compile_sweep());
    RUN(fbo3d_load_probe());
    RUN(fbo3d_raw_load_probe());
    RUN(fbo3d_compile_probe());
    RUN(fixed_programs(&seed));
    RUN(random_programs(400, &seed));
    RUN(texture_programs(&seed));
    RUN(sample_lifetime(&seed));
    RUN(iteration_limit(&seed));
    RUN(loop_registers(&seed));
    RUN(blend_color_high(&seed));
    RUN(epilogue_tests(&seed));
    RUN(keep_tag_masked_write());
    RUN(fs_stencil_pt_off());
    RUN(fs_stencil_pt_opaque(&seed));
    RUN(fs_stencil_pt_blend(&seed));
    RUN(fs_stencil_pt_logic(&seed));
    RUN(fs_stencil_pt_quiet());
    RUN(fs_stencil_pt_inert());
    RUN(fs_stencil_pt_two_face());
    RUN(unread_chains());
    RUN(work_arithmetic());
    RUN(work_plan(&seed));
    RUN(conditions());
    RUN(condition_words(&seed));
    RUN(condition_in_flow(&seed));
    RUN(condition_held(&seed));
    RUN(condition_lifetime(&seed));
    RUN(select_in_place(&seed));
    RUN(selects_short_of_temporaries(&seed));
    RUN(predicated_moves_of_a_restart());
    RUN(last_form_of_temporaries(&seed));
    RUN(coordinates_in_place(&seed));
    RUN(constant_liveness(&seed));
    RUN(constant_memory());
    RUN(constant_memory_index());
    RUN(unread_fetch());
    RUN(local_memory_layout(&seed));
    RUN(local_load_groups(&seed));
    RUN(local_flow(&seed));
    RUN(local_store_at_cap(&seed));
    RUN(local_quads(&seed));
    RUN(local_loop_cost(&seed));
    RUN(loop_reads());
    RUN(loop_limits(&seed));
    RUN(loop_prices());
    RUN(loop_draws());
    RUN(local_after_sample(&seed));
    RUN(local_unread());
    RUN(local_refusals());
    RUN(temps_spill(&seed));
    RUN(gradients_in_a_spill(&seed));
    RUN(spill_choice(&seed));
    RUN(literals_in_temporaries(&seed));
    RUN(reserved_constants(&seed));
    RUN(spill_beside_zero_uniform(&seed));
    RUN(srgb_in_use());
    RUN(lod_select_in_use());
    RUN(explicit_state_words());
    RUN(stride_levels_in_use());
    RUN(native_stride_single_level_in_flow());
    RUN(level_reads_in_uniform_flow());
    RUN(state_words_end_at_a_join());
    RUN(stride_linear_mip_in_use());
    RUN(container_in_use());
    RUN(gamma_beside_values());
    RUN(held_stride_level_in_flow());
    RUN(stride_trilinear_in_use());
    RUN(dead_read_beside_chain());
    RUN(depth_contract_cases());
    RUN(color_fractional_lod());
    RUN(color_lod_pressure());
    RUN(color_lod_unaffected());
    RUN(depth_levels_in_use());
    RUN(mixed_filters_in_use(&seed));
    RUN(depth_chain_shadow());
    RUN(unpadded_reads_keep_words());
    RUN(padded_cube_in_use());
    RUN(padded_cube_base());
    RUN(pot_chain_pressure());
    RUN(pot_chain_unit_reads());
    RUN(isolated_loop_program(&seed));
    RUN(bounded_loops());
    RUN(loop_budget());
    RUN(nested_loop_cap());
    RUN(render_family(&seed));
    RUN(render_inside(&seed));
    RUN(render_bytes(&seed));
    RUN(bob_mean_words());
    RUN(bob_band_taps());
    RUN(bob_refusals());
    RUN(video_family(&seed));
    RUN(pack_reads_sources_first());
    RUN(pack_keeps_pa0_sources());
    RUN(sopwm_asat_alpha_one());
    RUN(f32_edges());
    RUN(pack_rounds_exact_product());
    RUN(unpack_f16_nan_payload());
    RUN(test_nan_unordered());
    RUN(equality_of_infinities());
    RUN(direct_read_keeps_skipinv());
    RUN(quad_tail_skips_invalid());
    RUN(color_word_rounding());
    RUN(color_word_combine());
    RUN(color_word_shapes());
    RUN(color_word_random());
    RUN(color_word_rounded());
    for (unsigned blend = 0; blend < BLENDS; blend++)
        RUN(color_word_fog(blend));
    for (unsigned blend = 0; blend < BLENDS; blend++)
        RUN(color_word_fog_unclamped(blend));
    RUN(color_word_fog_computed());
    RUN(color_word_fog_of_uniforms());
    RUN(color_word_fog_of_coordinate());
    RUN(color_word_f32_colour());
    RUN(color_word_container());
    RUN(color_word_statements());
    RUN(color_word_alpha_test());
    RUN(color_word_alpha_dead());
    RUN(color_word_epilogues());
    RUN(color_word_scene_load());
    RUN(color_word_uniform());
    RUN(color_word_scalar_uniform());
    RUN(fold_candidates(false));
    RUN(fold_candidates(true));
    RUN(fold_fetches());
    RUN(color_word_ff_programs());
    RUN(packed_colour_issues());
    RUN(pa_layouts());
    RUN(flat_col0_f32());
    RUN(color_word_refusals());
    RUN(fdp_sums_the_repeat());
    RUN(pack_four_bytes_alternate());
    RUN(float_stride_levels());
    RUN(float_stride_levels_bias());
    RUN(float_linear_in_use());
    RUN(one_plane_linear_words());
    RUN(padded_volume_nearest(&seed));
    RUN(padded_volume_linear(&seed));
    RUN(padded_volume_mixed(&seed));
    RUN(padded_volume_mip(&seed));
    RUN(unit_filter_chain());
    RUN(unit_clamp_bias());
    RUN(volume_linear_in_use(&seed));
    RUN(volume_linear_oracle(&seed));
    RUN(texwrap_volume_rows(&seed));
    RUN(zero_uniform_products());
    RUN(wall_of_ones());
    RUN(random_products(&seed));
    RUN(colour_matrix_of_0_and_1(&seed));
    RUN(kernel_taps_of_0(&seed));
    RUN(zero_uniform_fallback());
    RUN(color_forms_anywhere());
    RUN(color_matrix_f16());
    if (!dump) {
        RUN(rounded_blend_terms());
        RUN(blend_color_below_feedback());
    }
    if (!dump)
        printf("work on uniforms: %u draws of the programs, %u of them left to the program\n",
               computed_draws, computed_left);
    printf("fragment backend: %u programs (%u words), %u checks, %u failures\n", programs,
           words_total, checks, failures);
    return failures ? 1 : 0;
}

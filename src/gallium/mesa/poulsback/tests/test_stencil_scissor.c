// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A stencil update under a draw mask smaller than the target takes the epilogue's stencil
 * punch-through variant (docs/internals/mesa/draw-state.md#fragment-state-and-blits). The context's own
 * gpu_fragment_bind decides: a draw that writes the stencil (a test on, a write mask, an
 * operation other than KEEP) with one reference, value mask and write mask on both faces, whose
 * viewport or enabled scissor leaves part of the target out, gets the key's stencil_pt, a pixel
 * program with a second phase and ISPA pass type 4 (2 for blending, a logic op and a draw that
 * writes no colour). A draw whose mask covers the target (a scissor equal to it, a viewport
 * larger, a disabled scissor), and one that only reads the stencil, writes nothing of it or has
 * no test, keep the key and the program of a draw without the variant. Two faces that differ in
 * reference or masks also set the key's two_face: the program tests the face and each face has its
 * own feedback words. A program with no room for the variant's ZABS issue (twelve iterations)
 * gives one up for it, one with an if round its per-pixel loops draws by its form without that if,
 * and a link that does not fit is refused by name: no such draw keeps the plain link for want of
 * room. A draw under an occlusion query that writes no colour, and a point or line draw, take the
 * variant as a triangle does. A program that discards, tests alpha or writes depth, under faces
 * that differ in function or operations alone, has the two-sided option on its visibility test and
 * is otherwise the program of equal faces; one that does none of these has one variant for both. A
 * point or line draw has the front face's stencil state alone, whichever program it has.
 * The fragment backend is real; the winsys's open-frame call and the backend's link are wrapped,
 * and the draw call records the key it was given. No GPU, GL or device.
 *
 * usage: poulsback-stencil-scissor */
#include "poulsback_context.c"
#include "nir_builder.h"
#include "sgx535_texture_words.h"

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

/* ---- the wrapped calls ---- */
static unsigned draw_calls, link_calls;
static uint8_t draw_pt, draw_two_face, draw_keep_tag;
/* The status the next links with the variant's bit return instead of linking; 0: link. */
static enum sgx535_fs_status forced_status;

uint64_t __wrap_poulsback_ws_render_open_frame(const struct poulsback_ws_render *r);
uint64_t __wrap_poulsback_ws_render_open_frame(const struct poulsback_ws_render *r)
{
    CHECK(!r);
    return 0;
}
const struct poulsback_frame_fragment *
__real_poulsback_fragment_draw(struct poulsback_fragment *f,
                               const struct poulsback_fragment_state *s, const char **refusal);
const struct poulsback_frame_fragment *
__wrap_poulsback_fragment_draw(struct poulsback_fragment *f,
                               const struct poulsback_fragment_state *s, const char **refusal);
const struct poulsback_frame_fragment *
__wrap_poulsback_fragment_draw(struct poulsback_fragment *f,
                               const struct poulsback_fragment_state *s, const char **refusal)
{
    draw_calls++;
    draw_pt = s->key.stencil_pt;
    draw_two_face = s->key.two_face;
    draw_keep_tag = s->key.keep_tag;
    return __real_poulsback_fragment_draw(f, s, refusal);
}

enum sgx535_fs_status __real_sgx535_fs_link(const struct sgx535_fs_program *,
                                            const struct sgx535_fs_epilogue_key *,
                                            struct sgx535_fs_variant *);
enum sgx535_fs_status __wrap_sgx535_fs_link(const struct sgx535_fs_program *,
                                            const struct sgx535_fs_epilogue_key *,
                                            struct sgx535_fs_variant *);
enum sgx535_fs_status __wrap_sgx535_fs_link(const struct sgx535_fs_program *body,
                                            const struct sgx535_fs_epilogue_key *key,
                                            struct sgx535_fs_variant *out)
{
    link_calls++;
    if (forced_status && key->stencil_pt) {
        memset(out, 0, sizeof(*out));
        out->stencil_pt = 1;
        return forced_status;
    }
    return __real_sgx535_fs_link(body, key, out);
}

/* ---- fragment programs: VAR0 passed through, or the sum of ten varyings and two texture reads
 * (the twelve iterations of the frame's pixel PDS) ---- */
static nir_def *varying(nir_builder *b, unsigned slot)
{
    nir_def *zero = nir_imm_int(b, 0);
    nir_def *bary = nir_load_barycentric_pixel(b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    return nir_load_interpolated_input(
        b, 4, 32, bary, zero, .dest_type = nir_type_float32,
        .io_semantics = {.location = VARYING_SLOT_VAR0 + slot, .num_slots = 1});
}
static nir_def *read_unit(nir_builder *b, nir_def *uv, unsigned unit)
{
    nir_tex_instr *tex = nir_tex_instr_create(b->shader, 1);
    tex->op = nir_texop_tex;
    tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
    tex->coord_components = 2;
    tex->dest_type = nir_type_float32;
    tex->texture_index = tex->sampler_index = unit;
    tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, nir_trim_vector(b, uv, 2));
    nir_def_init(&tex->instr, &tex->def, 4, 32);
    nir_builder_instr_insert(b, &tex->instr);
    return &tex->def;
}
static struct poulsback_fragment *fragment_of(unsigned varyings, unsigned textures, bool discard,
                                              bool depth)
{
    static const nir_shader_compiler_options options = {0};
    const char *refusal = NULL;
    nir_builder b =
        nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "stencil-scissor");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *uv = varying(&b, 0), *colour = uv;
    for (unsigned slot = 1; slot < varyings; slot++)
        colour = nir_fadd(&b, colour, varying(&b, slot));
    for (unsigned unit = 0; unit < textures; unit++)
        colour = nir_fadd(&b, colour, read_unit(&b, uv, unit));
    if (discard)
        nir_discard_if(&b, nir_flt(&b, nir_channel(&b, uv, 0), nir_imm_float(&b, .5f)));
    nir_store_output(&b, colour, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    if (depth)
        nir_store_output(&b, nir_channel(&b, uv, 0), zero, .write_mask = 1,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DEPTH, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "stencil scissor test program");
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    CHECK(f && !refusal);
    ralloc_free(b.shader);
    return f;
}

static struct poulsback_fragment *fragment(unsigned varyings, unsigned textures, bool discard)
{
    return fragment_of(varyings, textures, discard, false);
}

/* ---- the context: a 64x64 colour attachment with a depth and stencil buffer ---- */
static struct pipe_screen screen;
static struct state states[STATE_KINDS];
static struct pipe_resource colour_image = {.format = PIPE_FORMAT_B8G8R8A8_UNORM},
                            depth_image = {.format = PIPE_FORMAT_Z24_UNORM_S8_UINT};

static struct poulsback_context *context(struct poulsback_fragment *f)
{
    struct poulsback_context *c = calloc(1, sizeof(*c));
    CHECK(c);
    c->base.screen = &screen;
    c->fb.width = c->fb.height = 64;
    c->fb.nr_cbufs = 1;
    c->fb.cbufs[0] = (struct pipe_surface){.texture = &colour_image, .format = colour_image.format};
    c->fb.zsbuf = (struct pipe_surface){.texture = &depth_image, .format = depth_image.format};
    for (unsigned k = 0; k < STATE_KINDS; k++)
        c->bound[k] = &states[k];
    states[FS].kind = FS;
    states[FS].u.fs.backend = f;
    states[RASTER].u.raster =
        (struct pipe_rasterizer_state){.depth_clip_near = 1, .depth_clip_far = 1};
    memset(&states[DEPTH].u.depth, 0, sizeof(states[DEPTH].u.depth));
    memset(&states[BLEND].u.blend, 0, sizeof(states[BLEND].u.blend));
    states[BLEND].u.blend.rt[0].colormask = PIPE_MASK_RGBA;
    return c;
}
/* The window's viewport over a rectangle of the target, and the scissor with its flag. */
static void view(struct poulsback_context *c, int x, int y, unsigned w, unsigned h, bool scissor_on,
                 unsigned minx, unsigned miny, unsigned maxx, unsigned maxy)
{
    c->viewport.scale[0] = (float)w / 2;
    c->viewport.translate[0] = (float)x + (float)w / 2;
    c->viewport.scale[1] = -(float)h / 2;
    c->viewport.translate[1] = (float)y + (float)h / 2;
    c->viewport.scale[2] = c->viewport.translate[2] = .5f;
    c->scissor = (struct pipe_scissor_state){.minx = (uint16_t)minx,
                                             .miny = (uint16_t)miny,
                                             .maxx = (uint16_t)maxx,
                                             .maxy = (uint16_t)maxy};
    states[RASTER].u.raster.scissor = scissor_on;
    c->state_serial++;
}
/* The whole target, no scissor. */
static void whole(struct poulsback_context *c)
{
    view(c, 0, 0, 64, 64, false, 0, 0, 64, 64);
}
/* The left half by an enabled scissor. */
static void half_scissor(struct poulsback_context *c)
{
    view(c, 0, 0, 64, 64, true, 0, 0, 32, 64);
}
static struct pipe_stencil_state face(unsigned func, unsigned zpass, unsigned writemask)
{
    return (struct pipe_stencil_state){.enabled = 1,
                                       .func = func,
                                       .valuemask = 0xff,
                                       .writemask = writemask,
                                       .fail_op = PIPE_STENCIL_OP_KEEP,
                                       .zfail_op = PIPE_STENCIL_OP_KEEP,
                                       .zpass_op = zpass};
}
/* One-sided stencil, or none (func ALWAYS, REPLACE, all bits by default). */
static void stencil_state(struct poulsback_context *c, bool enabled, unsigned zpass,
                          unsigned writemask)
{
    struct pipe_depth_stencil_alpha_state *z = &states[DEPTH].u.depth;
    memset(z, 0, sizeof(*z));
    z->stencil[0] = face(PIPE_FUNC_ALWAYS, zpass, writemask);
    z->stencil[0].enabled = enabled;
    c->stencil_ref.ref_value[0] = c->stencil_ref.ref_value[1] = 0x55;
    c->state_serial++;
}
static void blend_state(struct poulsback_context *c, unsigned mask, bool blend)
{
    struct pipe_blend_state *b = &states[BLEND].u.blend;
    memset(b, 0, sizeof(*b));
    b->rt[0].colormask = mask;
    b->rt[0].blend_enable = blend;
    b->rt[0].rgb_src_factor = b->rt[0].alpha_src_factor = PIPE_BLENDFACTOR_SRC_ALPHA;
    b->rt[0].rgb_dst_factor = b->rt[0].alpha_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA;
    b->rt[0].rgb_func = b->rt[0].alpha_func = PIPE_BLEND_ADD;
    c->state_serial++;
}

/* What a draw handed the frame, kept: the result lives until the next draw. */
struct bound {
    uint32_t instructions, iterations, phase2, groups, ispa, bf_ispa, ispb, bf_ispb, ispc;
    uint32_t words[512];
    uint32_t constant_count, constants[SGX535_FS_MAX_CONSTANTS];
    uint8_t pt, two_face, keep_tag;
};
static char fake_query; /* the active query: the draw reads only that there is one */
static struct bound bind_prim(struct poulsback_context *c,
                              const struct poulsback_fragment_texture *textures,
                              enum mesa_prim mode)
{
    struct pipe_draw_info info = {.mode = mode};
    struct poulsback_fragment_texture none[SGX535_FS_MAX_SAMPLERS];
    const struct poulsback_frame_fragment *f;
    const char *refusal = NULL;
    uint8_t wants = 0;
    bool dirty;
    struct bound r = {0};
    memset(none, 0, sizeof(none));
    draw_calls = 0;
    draw_pt = draw_two_face = 0xff;
    f = gpu_fragment_bind(c, &info, textures ? textures : none, false, false,
                          poulsback_context_query_counter_peek(c), 0, 0, &wants, &dirty, &refusal);
    CHECK(f && !refusal && draw_calls == 1);
    r.pt = draw_pt, r.two_face = draw_two_face, r.keep_tag = draw_keep_tag;
    r.constant_count = f->constant_count;
    CHECK(f->constant_count <= SGX535_FS_MAX_CONSTANTS);
    if (f->constant_count)
        memcpy(r.constants, f->constants, f->constant_count * sizeof(uint32_t));
    r.instructions = f->instruction_count, r.iterations = f->iteration_count;
    r.phase2 = f->phase2, r.groups = f->isp_groups;
    r.ispa = f->isp[0], r.ispb = f->isp[1], r.bf_ispa = f->isp[3], r.bf_ispb = f->isp[4];
    r.ispc = f->isp[2];
    CHECK(f->instruction_count <= 256);
    if (f->instruction_count)
        memcpy(r.words, f->words, 2u * f->instruction_count * sizeof(uint32_t));
    return r;
}
static struct bound bind_draw(struct poulsback_context *c,
                              const struct poulsback_fragment_texture *textures)
{
    return bind_prim(c, textures, MESA_PRIM_TRIANGLES);
}
#define PASS_TYPE(w) ((w) >> 25 & 7u)
enum { NO_TAG_WRITE = 0x00200000u };

/* The draw as the packed state alone gives it: the key as the setters made it, without the
 * variant. */
static struct bound plain(struct poulsback_context *c, struct poulsback_fragment *f,
                          const struct poulsback_fragment_texture *textures)
{
    struct poulsback_fragment_state s;
    const struct poulsback_fragment_state *packed = poulsback_context_fragment_state(c, false);
    const struct poulsback_frame_fragment *g;
    const char *refusal = NULL;
    struct bound r = {0};
    CHECK(packed);
    s = *packed;
    for (uint32_t u = 0; u < SGX535_FS_MAX_SAMPLERS; ++u)
        s.texture[u] = textures && poulsback_fragment_samplers(f) >> u & 1u ? &textures[u] : NULL;
    g = poulsback_fragment_draw(f, &s, &refusal);
    CHECK(g && !refusal && !s.key.stencil_pt);
    r.instructions = g->instruction_count, r.iterations = g->iteration_count;
    r.phase2 = g->phase2, r.groups = g->isp_groups;
    r.ispa = g->isp[0], r.ispb = g->isp[1], r.bf_ispa = g->isp[3], r.bf_ispb = g->isp[4];
    if (g->instruction_count)
        memcpy(r.words, g->words, 2u * g->instruction_count * sizeof(uint32_t));
    return r;
}
static void same_as_plain(const struct bound *a, const struct bound *b)
{
    CHECK(a->instructions == b->instructions && a->iterations == b->iterations &&
          a->phase2 == b->phase2 && a->groups == b->groups);
    CHECK(!memcmp(a->words, b->words, sizeof(a->words)));
    CHECK(a->ispa == b->ispa && a->ispb == b->ispb && a->bf_ispa == b->bf_ispa &&
          a->bf_ispb == b->bf_ispb);
}

/* A draw that takes the variant: the key's bit, a pixel program with a second phase at an even
 * instruction, and the pass type in ISPA with the tag written; the ISP words are the plain
 * draw's but for that pass type. */
static void takes_variant(const struct bound *r, const struct bound *p, unsigned pass_type)
{
    CHECK(r->pt == 1 && r->instructions && r->phase2 && !(r->phase2 & 1u));
    CHECK(PASS_TYPE(r->ispa) == pass_type && !(r->ispa & NO_TAG_WRITE));
    CHECK((r->ispa & ~(7u << 25)) == (p->ispa & ~(7u << 25) & ~NO_TAG_WRITE));
    CHECK(r->groups == p->groups);
}
/* A draw that keeps the plain program (a macro: a failure names the case's line). */
#define KEEPS_PLAIN(c, f)                                                                          \
    do {                                                                                           \
        const struct bound r_ = bind_draw((c), NULL), p_ = plain((c), (f), NULL);                  \
        CHECK(r_.pt == 0 && r_.two_face == 0 && !r_.phase2);                                       \
        same_as_plain(&r_, &p_);                                                                   \
    } while (0)

/* The feedback words of a draw whose stencil faces both compare ALWAYS and REPLACE (the
 * ISP's operation 2) with the reference REF, value mask MASK and write mask WMASK, no depth
 * test, no alpha test: what the epilogue's FEEDBACK words hold for it, from the documented
 * layout. */
static void feedback_of(unsigned ref, unsigned mask, unsigned wmask, uint32_t w[2])
{
    const struct sgx535_fs_feedback fb = {.depth_func = PIPE_FUNC_ALWAYS,
                                          .stencil_func = PIPE_FUNC_ALWAYS,
                                          .stencil_ref = (uint8_t)ref,
                                          .stencil_mask = (uint8_t)mask,
                                          .stencil_writemask = (uint8_t)wmask,
                                          .stencil_zpass = 2,
                                          .back_func = PIPE_FUNC_ALWAYS,
                                          .back_zpass = 2,
                                          .alpha_func = PIPE_FUNC_ALWAYS};
    sgx535_fs_feedback_words(&fb, w);
}
/* Whether the SA block holds the four words in a row, as the link asks for them: FEEDBACK0 to 3. */
static bool has_words(const struct bound *r, const uint32_t words[4])
{
    for (uint32_t i = 0; i + 4 <= r->constant_count; i++)
        if (!memcmp(&r->constants[i], words, 4 * sizeof(uint32_t)))
            return true;
    return false;
}
/* A draw whose first face (the window's clockwise one) feeds back FIRST = {reference, value
 * mask, write mask} and the second SECOND takes the two-face variant: the key's bit, and the
 * four words in order, the second pair differing from the first in the reference, the value mask
 * and the write mask alone. */
static void two_faces(const struct bound *r, const unsigned first[3], const unsigned second[3])
{
    uint32_t a[2], b[2];
    feedback_of(first[0], first[1], first[2], a);
    feedback_of(second[0], second[1], second[2], b);
    CHECK(r->pt == 1 && r->two_face == 1);
    CHECK(has_words(r, (uint32_t[4]){a[0], a[1], b[0], b[1]}));
    CHECK(((a[0] ^ b[0]) & 0x0000ffffu) == 0 && ((a[1] ^ b[1]) & ~0x00ff0000u) == 0);
}

static void mask_and_state(void)
{
    struct poulsback_fragment *f = fragment(1, 0, false);
    struct poulsback_context *c = context(f);
    struct bound r, p;

    /* REPLACE under an enabled half scissor */
    stencil_state(c, true, PIPE_STENCIL_OP_REPLACE, 0xff);
    half_scissor(c);
    r = bind_draw(c, NULL);
    p = plain(c, f, NULL);
    takes_variant(&r, &p, 4);
    CHECK(PASS_TYPE(p.ispa) == 0 && !p.phase2);
    /* every writing operation counts, each face's */
    for (unsigned op = PIPE_STENCIL_OP_ZERO; op <= PIPE_STENCIL_OP_INVERT; op++) {
        stencil_state(c, true, op, 0xff);
        r = bind_draw(c, NULL);
        CHECK(r.pt == 1 && PASS_TYPE(r.ispa) == 4);
    }
    stencil_state(c, true, PIPE_STENCIL_OP_REPLACE, 0xff);
    /* a viewport smaller than the target, no scissor */
    view(c, 8, 8, 32, 32, false, 0, 0, 64, 64);
    r = bind_draw(c, NULL);
    p = plain(c, f, NULL);
    takes_variant(&r, &p, 4);
    CHECK(r.groups == p.groups);
    /* the scissor and the viewport together */
    view(c, 0, 0, 64, 64, true, 10, 10, 20, 20);
    CHECK(bind_draw(c, NULL).pt == 1);

    /* a mask that covers the target */
    view(c, 0, 0, 64, 64, true, 0, 0, 64, 64); /* a scissor equal to the target */
    KEEPS_PLAIN(c, f);
    view(c, 0, 0, 64, 64, true, 0, 0, 100, 100); /* a scissor larger than it */
    KEEPS_PLAIN(c, f);
    view(c, 0, 0, 128, 128, false, 0, 0, 64, 64); /* a viewport larger than it */
    KEEPS_PLAIN(c, f);
    view(c, -10, -10, 100, 100, false, 0, 0, 64, 64); /* a viewport around it */
    KEEPS_PLAIN(c, f);
    view(c, 0, 0, 64, 64, false, 0, 0, 32, 64); /* a half scissor that is not enabled */
    KEEPS_PLAIN(c, f);
    whole(c);
    KEEPS_PLAIN(c, f);

    /* a stencil that nothing writes, a write mask of zero, no test */
    half_scissor(c);
    stencil_state(c, true, PIPE_STENCIL_OP_KEEP, 0xff);
    KEEPS_PLAIN(c, f);
    stencil_state(c, true, PIPE_STENCIL_OP_REPLACE, 0);
    KEEPS_PLAIN(c, f);
    stencil_state(c, false, PIPE_STENCIL_OP_REPLACE, 0xff);
    KEEPS_PLAIN(c, f);

    /* two faces of one reference and mask pair that differ in function and operations */
    {
        struct pipe_depth_stencil_alpha_state *z = &states[DEPTH].u.depth;
        stencil_state(c, true, PIPE_STENCIL_OP_REPLACE, 0xff);
        z->stencil[1] = face(PIPE_FUNC_LESS, PIPE_STENCIL_OP_INCR, 0xff);
        c->state_serial++;
        r = bind_draw(c, NULL);
        p = plain(c, f, NULL);
        takes_variant(&r, &p, 4);
        CHECK(r.groups == 0x3fu && PASS_TYPE(r.bf_ispa) == 4 && !(r.bf_ispa & NO_TAG_WRITE));
        /* BF-ISPA differs from the plain one in the pass type alone, BF-ISPB not at all */
        CHECK((r.bf_ispa ^ p.bf_ispa) == 4u << 25 && r.bf_ispb == p.bf_ispb);
        /* the back face alone writes */
        z->stencil[0] = face(PIPE_FUNC_ALWAYS, PIPE_STENCIL_OP_KEEP, 0xff);
        c->state_serial++;
        CHECK(bind_draw(c, NULL).pt == 1);
        /* a draw of one reference takes the variant of one face */
        CHECK(bind_draw(c, NULL).two_face == 0);
        /* two faces that differ in the reference, the value mask or the write mask, each
         * alone or together: the variant that tests the face */
        for (unsigned differ = 1; differ < 8; differ++) {
            const unsigned first[3] = {0x55, 0xff, 0xff},
                           second[3] = {differ & 1u ? 0x33u : 0x55u, differ & 2u ? 0x0fu : 0xffu,
                                        differ & 4u ? 0x3cu : 0xffu};
            stencil_state(c, true, PIPE_STENCIL_OP_REPLACE, 0xff);
            z->stencil[1] = face(PIPE_FUNC_ALWAYS, PIPE_STENCIL_OP_REPLACE, (uint8_t)second[2]);
            z->stencil[1].valuemask = (uint8_t)second[1];
            c->stencil_ref.ref_value[1] = (uint8_t)second[0];
            c->state_serial++;
            r = bind_draw(c, NULL);
            p = plain(c, f, NULL);
            takes_variant(&r, &p, 4);
            two_faces(&r, first, second);
            CHECK(r.groups == 0x3fu && PASS_TYPE(r.bf_ispa) == 4);
            /* the window's front faces turn clockwise: the faces change places */
            states[RASTER].u.raster.front_ccw = 1;
            c->state_serial++;
            r = bind_draw(c, NULL);
            two_faces(&r, second, first);
            states[RASTER].u.raster.front_ccw = 0;
            c->state_serial++;
        }
        /* faces that differ but write nothing, or a mask over the whole target, keep the plain
         * program */
        stencil_state(c, true, PIPE_STENCIL_OP_KEEP, 0xff);
        z->stencil[1] = face(PIPE_FUNC_ALWAYS, PIPE_STENCIL_OP_KEEP, 0xff);
        c->stencil_ref.ref_value[1] = 0x33;
        c->state_serial++;
        KEEPS_PLAIN(c, f);
        stencil_state(c, true, PIPE_STENCIL_OP_REPLACE, 0xff);
        z->stencil[1] = face(PIPE_FUNC_ALWAYS, PIPE_STENCIL_OP_REPLACE, 0xff);
        c->stencil_ref.ref_value[1] = 0x33;
        c->state_serial++;
        whole(c);
        KEEPS_PLAIN(c, f);
        half_scissor(c);
        /* a colour write that is translucent stays translucent for both faces */
        blend_state(c, PIPE_MASK_RGBA, true);
        r = bind_draw(c, NULL);
        p = plain(c, f, NULL);
        takes_variant(&r, &p, 2);
        CHECK(r.two_face == 1 && PASS_TYPE(r.bf_ispa) == 2);
        blend_state(c, 0, false);
        r = bind_draw(c, NULL);
        p = plain(c, f, NULL);
        takes_variant(&r, &p, 2);
        CHECK(r.two_face == 1 && !p.instructions);
        blend_state(c, PIPE_MASK_RGBA, false);
    }
    free(c);
    poulsback_fragment_destroy(f);
}

/* A body that discards already takes the visibility path: it keeps its program with the bit set,
 * and two faces that differ in reference or masks keep the refusal of a visibility test. */
static void discard_body(void)
{
    struct poulsback_fragment *f = fragment(1, 0, true);
    struct poulsback_context *c = context(f);
    struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES};
    struct poulsback_fragment_texture none[SGX535_FS_MAX_SAMPLERS];
    struct pipe_depth_stencil_alpha_state *z = &states[DEPTH].u.depth;
    const char *refusal = NULL;
    uint8_t wants = 0;
    bool dirty;
    struct bound r, p;
    memset(none, 0, sizeof(none));
    stencil_state(c, true, PIPE_STENCIL_OP_REPLACE, 0xff);
    half_scissor(c);
    r = bind_draw(c, NULL);
    p = plain(c, f, NULL);
    CHECK(r.pt == 1 && r.phase2 && PASS_TYPE(r.ispa) == 4);
    same_as_plain(&r, &p);
    z->stencil[1] = face(PIPE_FUNC_ALWAYS, PIPE_STENCIL_OP_REPLACE, 0xff);
    c->stencil_ref.ref_value[1] = 0x33;
    c->state_serial++;
    CHECK(!gpu_fragment_bind(c, &info, none, false, false, 0, 0, 0, &wants, &dirty, &refusal) &&
          refusal && strstr(refusal, "two stencil references"));
    free(c);
    poulsback_fragment_destroy(f);
}

/* Whether A is B but for the two-sided option (bit 5 of the second word) of one instruction. */
static bool option_added(const struct bound *a, const struct bound *b)
{
    unsigned added = 0;
    CHECK(a->instructions == b->instructions && a->phase2 == b->phase2 &&
          a->iterations == b->iterations);
    for (uint32_t i = 0; i < 2u * a->instructions; i++) {
        const uint32_t differ = a->words[i] ^ b->words[i];
        CHECK(!differ || (i & 1u && a->words[i] - b->words[i] == 0x20u && i < 2u * a->phase2));
        added += differ != 0;
    }
    CHECK(added < 2);
    return added;
}
/* A point's or line's draw A under faces that differ: that of B, whose faces both are the front one,
 * the words, the feedback and the ISP state. */
static void front_alone(const struct bound *a, const struct bound *b)
{
    same_as_plain(a, b);
    CHECK(a->pt == b->pt && !a->two_face && a->ispc == b->ispc && !(a->groups & 0x38u));
    CHECK(a->constant_count == b->constant_count &&
          !memcmp(a->constants, b->constants, a->constant_count * sizeof(uint32_t)));
}
/* Two faces of one reference and mask pair with a function or an operation of their own: a program
 * that decides on its pixel says so to the ISP, whichever faces a triangle draw has and whatever its
 * mask. Equal faces and a stencil test that is off keep its words, and a program without a visibility
 * test, an alpha test that always passes too, is linked once for both. Points and lines have the
 * front face's state at the first attempt, also beside a back face with a reference or masks of its
 * own. Each winding is the front in a window and in a texture target, whose rows run upwards. */
static void operations_of_two_faces(void)
{
    enum { PLAIN, PASSES, ALPHA, DISCARD, DEPTH_OUTPUT, KINDS };
    static const enum mesa_prim modes[] = {MESA_PRIM_TRIANGLES, MESA_PRIM_LINES, MESA_PRIM_POINTS};
    static const unsigned culls[] = {PIPE_FACE_NONE, PIPE_FACE_FRONT, PIPE_FACE_BACK};
    for (unsigned k = 0; k < KINDS * 2u * 2u * 2u * ARRAY_SIZE(culls) * ARRAY_SIZE(modes); k++) {
        const unsigned kind = k % KINDS, at = k / KINDS;
        const enum mesa_prim mode = modes[at / 24u];
        const bool cut = at & 1u, texture = at >> 2 & 1u, decides = kind >= ALPHA;
        const bool area = mode == MESA_PRIM_TRIANGLES;
        struct poulsback_fragment *f = fragment_of(1, 0, kind == DISCARD, kind == DEPTH_OUTPUT);
        struct poulsback_context *c = context(f);
        struct pipe_depth_stencil_alpha_state *z = &states[DEPTH].u.depth;
        struct pipe_stencil_state *back = &z->stencil[1];
        stencil_state(c, true, PIPE_STENCIL_OP_REPLACE, 0xff);
        z->alpha_enabled = kind == PASSES || kind == ALPHA;
        z->alpha_func = kind == ALPHA ? PIPE_FUNC_GREATER : PIPE_FUNC_ALWAYS;
        z->alpha_ref_value = .5f;
        states[RASTER].u.raster.front_ccw = at >> 1 & 1u;
        states[RASTER].u.raster.cull_face = culls[at / 8u % 3u];
        cut ? half_scissor(c) : whole(c);
        if (texture)
            c->viewport.scale[1] = -c->viewport.scale[1];
        const struct bound equal = bind_prim(c, NULL, mode);
        CHECK(!equal.phase2 == (!decides && !cut));
        for (unsigned differ = 0; differ < (area ? 4u : 7u); differ++) {
            *back = z->stencil[0];
            c->stencil_ref.ref_value[1] = differ == 4 ? 0x33 : 0x55;
            if (differ == 0)
                back->func = PIPE_FUNC_LESS;
            else if (differ == 1)
                back->fail_op = PIPE_STENCIL_OP_INVERT;
            else if (differ == 2)
                back->zfail_op = PIPE_STENCIL_OP_INCR;
            else if (differ == 3)
                back->zpass_op = PIPE_STENCIL_OP_DECR_WRAP;
            else if (differ == 5)
                back->valuemask = 0x0f;
            else if (differ == 6)
                back->writemask = 0x3c;
            c->state_serial++;
            link_calls = 0;
            const struct bound two = bind_prim(c, NULL, mode);
            if (!area) {
                front_alone(&two, &equal);
                CHECK(!link_calls);
                continue;
            }
            CHECK(two.groups == 0x3fu && !two.two_face);
            CHECK(option_added(&two, &equal) == decides);
            CHECK(link_calls == (decides && !differ));
        }
        /* equal faces again, by the first variant */
        *back = z->stencil[0];
        c->state_serial++;
        link_calls = 0;
        struct bound r = bind_prim(c, NULL, mode);
        CHECK(!link_calls && !option_added(&r, &equal));
        /* the same faces without the test */
        back->zpass_op = PIPE_STENCIL_OP_DECR;
        z->stencil[0].enabled = back->enabled = 0;
        z->depth_enabled = z->depth_writemask = 1;
        c->state_serial++;
        r = bind_prim(c, NULL, mode);
        CHECK(r.groups == 3u && (cut && !decides ? !r.phase2 : !option_added(&r, &equal)));
        free(c);
        poulsback_fragment_destroy(f);
    }
}

/* The colour write of the draw changes the pass type and the program, not the decision. */
static void colour_write(void)
{
    struct poulsback_fragment *f = fragment(1, 0, false);
    struct poulsback_context *c = context(f);
    struct bound opaque, r, p;
    stencil_state(c, true, PIPE_STENCIL_OP_REPLACE, 0xff);
    half_scissor(c);
    opaque = bind_draw(c, NULL);
    CHECK(opaque.pt == 1 && PASS_TYPE(opaque.ispa) == 4);
    /* a colour mask below 15 stays opaque */
    blend_state(c, PIPE_MASK_RGB, false);
    r = bind_draw(c, NULL);
    CHECK(r.pt == 1 && PASS_TYPE(r.ispa) == 4 && r.phase2);
    /* blending is translucent */
    blend_state(c, PIPE_MASK_RGBA, true);
    r = bind_draw(c, NULL);
    p = plain(c, f, NULL);
    takes_variant(&r, &p, 2);
    CHECK(PASS_TYPE(p.ispa) == 1);
    /* a draw that writes no colour: translucent, a task with a program and its tag kept */
    blend_state(c, 0, false);
    r = bind_draw(c, NULL);
    p = plain(c, f, NULL);
    takes_variant(&r, &p, 2);
    CHECK(p.ispa & NO_TAG_WRITE);
    CHECK(!p.instructions && !p.phase2);
    CHECK((r.ispb & 0xf0u) == 0);
    /* and without the stencil write the task is still omitted */
    stencil_state(c, true, PIPE_STENCIL_OP_KEEP, 0xff);
    r = bind_draw(c, NULL);
    CHECK(r.pt == 0 && !r.instructions && (r.ispa & NO_TAG_WRITE));
    free(c);
    poulsback_fragment_destroy(f);
}

/* The variant's ZABS issue is a thirteenth for a program that reads ten varyings and two
 * textures: the draw's body gives up an issue for it, and a program with one issue less takes it as
 * it is. */
static void iteration_limit(void)
{
    struct sgx535_texture_layout layout;
    const struct sgx535_texture_sampler repeat = {
        .wrap = {SGX535_WRAP_REPEAT, SGX535_WRAP_REPEAT, SGX535_WRAP_CLAMP_TO_EDGE}};
    const struct sgx535_texture_view view0 = {0};
    struct poulsback_fragment_texture texture[SGX535_FS_MAX_SAMPLERS];
    memset(texture, 0, sizeof(texture));
    CHECK(sgx535_texture_layout_init(&layout, SGX535_TEXTURE_2D, SGX535_TEXEL_U8, 32, 32, 1, 0,
                                     false) == SGX535_TEXTURE_OK);
    for (unsigned unit = 0; unit < 2; unit++) {
        texture[unit] = (struct poulsback_fragment_texture){
            .form = {.result = SGX535_FS_RESULT_U8,
                     .swizzle = {SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_ZERO,
                                 SGX535_FS_SWIZZLE_ZERO, SGX535_FS_SWIZZLE_R}},
            .handle = 100 + unit,
            .width = 32,
            .height = 32};
        CHECK(sgx535_texture_words(&layout, &repeat, &view0, 0x50000000, &texture[unit].words) ==
              SGX535_TEXTURE_OK);
    }
    for (unsigned textures = 1; textures < 3; textures++) {
        struct poulsback_fragment *f = fragment(10, textures, false);
        struct poulsback_context *c = context(f);
        struct bound r, p;
        stencil_state(c, true, PIPE_STENCIL_OP_REPLACE, 0xff);
        half_scissor(c);
        r = bind_draw(c, texture);
        p = plain(c, f, texture);
        CHECK(p.iterations == 10u + textures);
        if (textures == 1) {
            /* eleven issues and ZABS: twelve fit */
            takes_variant(&r, &p, 4);
            CHECK(r.iterations == 12);
        } else {
            takes_variant(&r, &p, 4);
            CHECK(r.iterations == 12);
            /* and two faces of different references */
            states[DEPTH].u.depth.stencil[1] =
                face(PIPE_FUNC_ALWAYS, PIPE_STENCIL_OP_REPLACE, 0xff);
            c->stencil_ref.ref_value[1] = 0x33;
            c->state_serial++;
            r = bind_draw(c, texture);
            p = plain(c, f, texture);
            takes_variant(&r, &p, 4);
            CHECK(r.two_face == 1 && r.iterations == 12);
        }
        free(c);
        poulsback_fragment_destroy(f);
    }
}

/* A draw under an occlusion query that writes no colour keeps its tag: the key's keep_tag. With the
 * stencil variant the object is already the translucent one that writes its tag, and the link
 * ignores keep_tag, so the program is the one without the query. */
static void query_tag(void)
{
    struct poulsback_fragment *f = fragment(1, 0, false);
    struct poulsback_context *c = context(f);
    struct pipe_depth_stencil_alpha_state *z = &states[DEPTH].u.depth;
    struct bound plain_draw, tagged;
    stencil_state(c, true, PIPE_STENCIL_OP_REPLACE, 0xff);
    half_scissor(c);
    blend_state(c, 0, false);
    plain_draw = bind_draw(c, NULL);
    CHECK(plain_draw.pt == 1 && plain_draw.keep_tag == 0);
    c->query_active = (struct poulsback_query *)&fake_query;
    tagged = bind_draw(c, NULL);
    CHECK(tagged.pt == 1 && tagged.keep_tag == 1);
    CHECK(tagged.phase2 && !(tagged.phase2 & 1u) && PASS_TYPE(tagged.ispa) == 2);
    CHECK(!(tagged.ispa & NO_TAG_WRITE) && tagged.ispa == plain_draw.ispa);
    CHECK((tagged.ispb ^ plain_draw.ispb) == 8u); /* the query's counter */
    CHECK(tagged.instructions == plain_draw.instructions && tagged.phase2 == plain_draw.phase2);
    CHECK(!memcmp(tagged.words, plain_draw.words, sizeof(tagged.words)));
    /* two faces that differ: the same, with the face test */
    z->stencil[1] = face(PIPE_FUNC_ALWAYS, PIPE_STENCIL_OP_REPLACE, 0xff);
    c->stencil_ref.ref_value[1] = 0x33;
    c->state_serial++;
    tagged = bind_draw(c, NULL);
    CHECK(tagged.pt == 1 && tagged.two_face == 1 && tagged.keep_tag == 1 && tagged.phase2);
    CHECK(PASS_TYPE(tagged.ispa) == 2 && !(tagged.ispa & NO_TAG_WRITE));
    /* without the stencil write the draw keeps its tag as before: an opaque pass type 0 object */
    stencil_state(c, true, PIPE_STENCIL_OP_KEEP, 0xff);
    tagged = bind_draw(c, NULL);
    CHECK(tagged.pt == 0 && tagged.two_face == 0 && tagged.keep_tag == 1);
    CHECK(PASS_TYPE(tagged.ispa) == 0 && !(tagged.ispa & NO_TAG_WRITE) && !(tagged.phase2));
    free(c);
    poulsback_fragment_destroy(f);
}

/* Points and lines are not faces, but a stencil write of either under a cut mask is the same
 * decision, with the front face's state alone: two faces that differ never set two_face, as the
 * register of the face test is undefined for them. A back face alone that writes is no write. */
static void primitives(void)
{
    static const enum mesa_prim modes[] = {MESA_PRIM_POINTS, MESA_PRIM_LINES};
    struct poulsback_fragment *f = fragment(1, 0, false);
    struct poulsback_context *c = context(f);
    struct pipe_depth_stencil_alpha_state *z = &states[DEPTH].u.depth;
    for (unsigned m = 0; m < 2; m++) {
        struct bound r, whole_draw, equal;
        stencil_state(c, true, PIPE_STENCIL_OP_REPLACE, 0xff);
        whole(c);
        whole_draw = bind_prim(c, NULL, modes[m]);
        CHECK(whole_draw.pt == 0 && !whole_draw.phase2);
        half_scissor(c);
        equal = bind_prim(c, NULL, modes[m]);
        takes_variant(&equal, &whole_draw, 4);
        CHECK(equal.two_face == 0);
        /* two faces that differ */
        z->stencil[1] = face(PIPE_FUNC_ALWAYS, PIPE_STENCIL_OP_REPLACE, 0xff);
        c->stencil_ref.ref_value[1] = 0x33;
        c->state_serial++;
        whole(c);
        whole_draw = bind_prim(c, NULL, modes[m]);
        CHECK(whole_draw.pt == 0 && whole_draw.two_face == 0 && !whole_draw.phase2);
        half_scissor(c);
        r = bind_prim(c, NULL, modes[m]);
        front_alone(&r, &equal);
        /* a stencil that nothing writes keeps the plain program, whatever the back face does */
        for (unsigned back = 0; back < 2; back++) {
            stencil_state(c, true, PIPE_STENCIL_OP_KEEP, 0xff);
            if (back)
                z->stencil[1] = face(PIPE_FUNC_ALWAYS, PIPE_STENCIL_OP_REPLACE, 0xff);
            r = bind_prim(c, NULL, modes[m]);
            CHECK(r.pt == 0 && r.two_face == 0 && !r.phase2);
        }
    }
    free(c);
    poulsback_fragment_destroy(f);
}

/* A refused link is not tried again without the bit: the draw is refused, for want of room by a
 * name of its own. */
static void link_status(void)
{
    static const enum sgx535_fs_status statuses[] = {SGX535_FS_ERR_LIMIT, SGX535_FS_ERR_ARGUMENT,
                                                     SGX535_FS_ERR_UNSUPPORTED};
    for (unsigned i = 0; i < 3; i++) {
        struct poulsback_fragment *f = fragment(1, 0, false);
        struct poulsback_context *c = context(f);
        struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES};
        struct poulsback_fragment_texture none[SGX535_FS_MAX_SAMPLERS];
        const struct poulsback_frame_fragment *g;
        const char *refusal = NULL;
        uint8_t wants = 0;
        bool dirty;
        memset(none, 0, sizeof(none));
        stencil_state(c, true, PIPE_STENCIL_OP_REPLACE, 0xff);
        half_scissor(c);
        forced_status = statuses[i];
        link_calls = 0;
        g = gpu_fragment_bind(c, &info, none, false, false, 0, 0, 0, &wants, &dirty, &refusal);
        forced_status = 0;
        CHECK(!g && refusal && link_calls >= 1);
        CHECK(!strcmp(refusal, i ? "the epilogue"
                                 : "no room for the stencil workaround of a cut draw mask"));
        free(c);
        poulsback_fragment_destroy(f);
    }
}

/* VAR0.x < 0.5 round a loop of as many rounds as the first uniform says. */
static nir_shader *guarded_loop(void)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "guarded-loop");
    nir_def *zero = nir_imm_int(&b, 0), *in = varying(&b, 0);
    nir_def *rounds =
        nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_int32);
    nir_variable *sum = nir_local_variable_create(b.impl, glsl_vec4_type(), "sum");
    nir_variable *at = nir_local_variable_create(b.impl, glsl_int_type(), "at");
    nir_store_var(&b, sum, nir_imm_vec4(&b, 0, 0, 0, 1), 15);
    nir_store_var(&b, at, zero, 1);
    nir_push_if(&b, nir_flt(&b, nir_channel(&b, in, 0), nir_imm_float(&b, .5f)));
    nir_push_loop(&b);
    nir_push_if(&b, nir_ige(&b, nir_load_var(&b, at), rounds));
    nir_jump(&b, nir_jump_break);
    nir_pop_if(&b, NULL);
    nir_store_var(&b, sum, nir_fadd(&b, nir_fmul(&b, nir_load_var(&b, sum), in), in), 15);
    nir_store_var(&b, at, nir_iadd_imm(&b, nir_load_var(&b, at), 1), 1);
    nir_pop_loop(&b, NULL);
    nir_pop_if(&b, NULL);
    nir_store_output(&b, nir_load_var(&b, sum), zero, .write_mask = 15,
                     .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "guarded loop test program");
    return b.shader;
}

/* A program that keeps an if round its loops links no second phase: a draw that needs one, by the
 * stencil or by an alpha test, takes the program's other form, made once, and every other draw the
 * first one. A stencil write takes it under a whole mask too, as its bands cut the mask. */
static void loop_guard(void)
{
    static const uint32_t rounds[4] = {3};
    const char *refusal = NULL;
    nir_shader *nir = guarded_loop();
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, nir, &refusal);
    CHECK(f && !refusal && poulsback_fragment_guarded(f));
    struct poulsback_context *c = context(f);
    struct state *fs = &states[FS];
    const enum mesa_prim mode = MESA_PRIM_TRIANGLES;
    fs->u.fs.nir = nir, fs->u.fs.guarded = true;
    c->constant[1].data = (void *)rounds, c->constant[1].bytes = sizeof(rounds);
    /* no stencil write, without a cut and with one */
    for (unsigned cut = 0; cut < 2; cut++) {
        stencil_state(c, true, PIPE_STENCIL_OP_KEEP, 0xff);
        cut ? half_scissor(c) : whole(c);
        unguarded_prepare(c, mode);
        CHECK(!fs->u.fs.unguarded_tried && draw_fragment(c, mode) == f);
        const struct bound r = bind_draw(c, NULL);
        CHECK(r.pt == 0 && !r.phase2);
    }
    /* the stencil write, over the whole target */
    whole(c);
    stencil_state(c, true, PIPE_STENCIL_OP_REPLACE, 0xff);
    unguarded_prepare(c, mode);
    struct poulsback_fragment *other = fs->u.fs.unguarded;
    CHECK(fs->u.fs.unguarded_tried && other && other != f && !poulsback_fragment_guarded(other));
    CHECK(poulsback_fragment_loops_at_all(other) && draw_fragment(c, mode) == other);
    struct bound r = bind_draw(c, NULL);
    CHECK(r.pt == 0 && !r.phase2);
    /* its bands, and the write under a cut */
    c->banded = true, c->band = (struct sgx535_rect){0, 0, (int32_t)c->fb.width, 16};
    CHECK(draw_fragment(c, mode) == other);
    r = bind_draw(c, NULL);
    CHECK(r.pt == 1 && r.phase2 && PASS_TYPE(r.ispa) == 4);
    c->banded = false;
    half_scissor(c);
    CHECK(draw_fragment(c, mode) == other);
    r = bind_draw(c, NULL);
    CHECK(r.pt == 1 && r.phase2 && PASS_TYPE(r.ispa) == 4);
    /* a program refused at its creation has no form to replace */
    fs->u.fs.backend = NULL;
    CHECK(!draw_fragment(c, mode));
    fs->u.fs.backend = f;
    /* back to the first form, and an alpha test alone */
    whole(c);
    stencil_state(c, false, PIPE_STENCIL_OP_KEEP, 0xff);
    CHECK(draw_fragment(c, mode) == f && !bind_draw(c, NULL).phase2);
    states[DEPTH].u.depth.alpha_enabled = 1;
    states[DEPTH].u.depth.alpha_func = PIPE_FUNC_GREATER;
    states[DEPTH].u.depth.alpha_ref_value = .5f;
    states[DEPTH].u.depth.depth_enabled = states[DEPTH].u.depth.depth_writemask = 1;
    c->state_serial++;
    unguarded_prepare(c, mode);
    CHECK(fs->u.fs.unguarded == other && draw_fragment(c, mode) == other);
    r = bind_draw(c, NULL);
    CHECK(r.pt == 0 && r.phase2);
    fs->u.fs.unguarded = NULL, fs->u.fs.unguarded_tried = false, fs->u.fs.nir = NULL;
    fs->u.fs.guarded = false;
    free(c);
    poulsback_fragment_destroy(other);
    poulsback_fragment_destroy(f);
    ralloc_free(nir);
}

int main(void)
{
    mask_and_state();
    colour_write();
    discard_body();
    operations_of_two_faces();
    iteration_limit();
    query_tag();
    primitives();
    link_status();
    loop_guard();
    printf("poulsback-stencil-scissor: %u checks\n", checks);
    return 0;
}

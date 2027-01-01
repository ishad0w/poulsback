// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A colour-masked draw under an active occlusion query (docs/internals/mesa/draw-state.md#occlusion-queries):
 * the query counts an object that keeps its tag, and ISPA's NO_TAG_WRITE, which a draw with no
 * colour effect takes, is not counted. The context's own gpu_fragment_bind decides: with a
 * query counter a draw whose key writes no colour (a zero mask, logic NOOP, blend ZERO and ONE)
 * gets keep_tag, links to the masked write of mask 0 (a pixel program, pass type 0, ISPA bit 21
 * clear, ISPB UPASSCTL 0 with VISTEST and VISREG) and reaches the frame as a real program; with
 * no counter (no query, a paused one) the key, the program and the ISP words are those of a
 * draw without a query. Draws that write colour, and the depth-only sink's, are not changed.
 * The fragment backend is real; the winsys's open-frame call is wrapped, and the draw calls
 * record the key they were given. No GPU, GL or device.
 *
 * usage: poulsback-query-mask */
#include "poulsback_context.c"
#include "nir_builder.h"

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
static unsigned draw_calls, sink_calls;
static uint8_t draw_tag, sink_tag, draw_translucent;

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
    draw_tag = s->key.keep_tag;
    draw_translucent = s->key.alpha_translucent;
    return __real_poulsback_fragment_draw(f, s, refusal);
}
const struct poulsback_frame_fragment *
__real_poulsback_fragment_draw_depth_sink(struct poulsback_fragment *f,
                                          const struct poulsback_fragment_state *s,
                                          const char **refusal, bool depth_copy);
const struct poulsback_frame_fragment *
__wrap_poulsback_fragment_draw_depth_sink(struct poulsback_fragment *f,
                                          const struct poulsback_fragment_state *s,
                                          const char **refusal, bool depth_copy);
const struct poulsback_frame_fragment *
__wrap_poulsback_fragment_draw_depth_sink(struct poulsback_fragment *f,
                                          const struct poulsback_fragment_state *s,
                                          const char **refusal, bool depth_copy)
{
    sink_calls++;
    sink_tag = s->key.keep_tag;
    return __real_poulsback_fragment_draw_depth_sink(f, s, refusal, depth_copy);
}

/* ---- fragment programs: VAR0 passed through; or none at all ---- */
static nir_shader *program(bool empty)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "query-mask");
    if (!empty) {
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *uv = nir_load_interpolated_input(
            &b, 4, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        nir_store_output(&b, uv, zero, .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    }
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "query mask test program");
    return b.shader;
}
static struct poulsback_fragment *fragment(bool empty)
{
    const char *refusal = NULL;
    nir_shader *nir = program(empty);
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, nir, &refusal);
    CHECK(f && !refusal);
    ralloc_free(nir);
    return f;
}

/* ---- the context: a colour attachment with a depth buffer, as a scene with a query draws ---- */
static struct pipe_screen screen;
static struct state states[STATE_KINDS];
static struct pipe_resource colour_image = {.format = PIPE_FORMAT_B8G8R8A8_UNORM},
                            depth_image = {.format = PIPE_FORMAT_Z24_UNORM_S8_UINT},
                            sink_image = {.format = PIPE_FORMAT_B8G8R8A8_UNORM};
static char fake_query; /* the active query: the draw reads only that there is one */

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
    /* the viewport covers the target: a stencil write under a smaller draw mask takes the
     * stencil punch-through variant (test_stencil_scissor.c), which these draws do not test */
    c->viewport.scale[0] = c->viewport.translate[0] = 32.0f;
    c->viewport.scale[1] = -32.0f, c->viewport.translate[1] = 32.0f;
    c->viewport.scale[2] = c->viewport.translate[2] = .5f;
    memset(&states[DEPTH].u.depth, 0, sizeof(states[DEPTH].u.depth));
    states[DEPTH].u.depth.depth_enabled = true;
    states[DEPTH].u.depth.depth_writemask = true;
    states[DEPTH].u.depth.depth_func = PIPE_FUNC_LESS;
    return c;
}
/* The blend state of a draw: a colour mask, a logic op or blend factors. */
static void blend_state(struct poulsback_context *c, unsigned mask, bool logic, unsigned op,
                        bool blend, unsigned src, unsigned dst)
{
    struct pipe_blend_state *b = &states[BLEND].u.blend;
    memset(b, 0, sizeof(*b));
    b->rt[0].colormask = mask;
    b->logicop_enable = logic;
    b->logicop_func = op;
    b->rt[0].blend_enable = blend;
    b->rt[0].rgb_src_factor = b->rt[0].alpha_src_factor = src;
    b->rt[0].rgb_dst_factor = b->rt[0].alpha_dst_factor = dst;
    b->rt[0].rgb_func = b->rt[0].alpha_func = PIPE_BLEND_ADD;
    c->state_serial++;
}

/* What a draw handed the frame, kept: the result lives until the next draw. */
struct bound {
    uint32_t instructions, iterations, constants, phase2, groups, ispa, ispb, rest[4], words[64];
    uint64_t id;
    uint8_t tag;
    unsigned draws, sinks;
};
static struct bound bind_draw(struct poulsback_context *c)
{
    struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES};
    struct poulsback_fragment_texture textures[SGX535_FS_MAX_SAMPLERS];
    const struct poulsback_frame_fragment *f;
    const char *refusal = NULL;
    uint8_t wants = 0;
    bool dirty;
    struct bound r = {0};
    memset(textures, 0, sizeof(textures));
    /* the counter as gpu_operation takes it */
    const uint8_t counter = poulsback_context_query_counter_peek(c);
    draw_calls = sink_calls = 0;
    draw_tag = sink_tag = 0xff;
    f = gpu_fragment_bind(c, &info, textures, false, false, counter, 0, 0, &wants, &dirty,
                          &refusal);
    CHECK(f && !refusal);
    r.draws = draw_calls, r.sinks = sink_calls;
    r.tag = r.draws ? draw_tag : sink_tag;
    r.instructions = f->instruction_count, r.iterations = f->iteration_count;
    r.constants = f->constant_count, r.phase2 = f->phase2, r.id = f->id;
    r.groups = f->isp_groups, r.ispa = f->isp[0], r.ispb = f->isp[1];
    memcpy(r.rest, &f->isp[2], sizeof(r.rest));
    CHECK(f->instruction_count <= 32);
    if (f->instruction_count)
        memcpy(r.words, f->words, 2u * f->instruction_count * sizeof(uint32_t));
    return r;
}
/* The same state's draw as the context would make it without a query: from the packed state
 * alone, the key as the setters made it. */
static struct bound unqueried(struct poulsback_context *c)
{
    struct bound r = {0};
    struct poulsback_fragment_state s;
    const struct poulsback_fragment_state *packed = poulsback_context_fragment_state(c, false);
    const struct poulsback_frame_fragment *f;
    const char *refusal = NULL;
    CHECK(packed);
    s = *packed;
    f = poulsback_fragment_draw(states[FS].u.fs.backend, &s, &refusal);
    CHECK(f && !refusal && !s.key.keep_tag);
    r.instructions = f->instruction_count, r.iterations = f->iteration_count;
    r.constants = f->constant_count, r.phase2 = f->phase2, r.id = f->id;
    r.groups = f->isp_groups, r.ispa = f->isp[0], r.ispb = f->isp[1];
    memcpy(r.rest, &f->isp[2], sizeof(r.rest));
    if (f->instruction_count)
        memcpy(r.words, f->words, 2u * f->instruction_count * sizeof(uint32_t));
    return r;
}

enum { NO_TAG_WRITE = 0x00200000u, NO_DEPTH_WRITE = 0x00100000u, UPASSCTL = 0xf0u, VIS = 0xfu };
#define PASS_TYPE(w) ((w) >> 25 & 7u)
/* A query's tag-keeping object differs from the draw's no-query words in ISPA's bit 21 alone (an
 * opaque pass, type 0; docs/internals/compiler/index.md, fragment backend, has the device evidence), and in
 * ISPB's counter. */
#define TAGGED_ISPA NO_TAG_WRITE

/* A draw with no query, or one the query does not count: the program as the draw alone gives it. */
static void same_as_unqueried(const struct bound *a, const struct bound *b)
{
    CHECK(a->instructions == b->instructions && a->iterations == b->iterations &&
          a->constants == b->constants && a->phase2 == b->phase2);
    CHECK(!memcmp(a->words, b->words, sizeof(a->words)));
    CHECK(a->ispa == b->ispa && !memcmp(a->rest, b->rest, sizeof(a->rest)));
}

static void masked_draws(void)
{
    struct poulsback_fragment *f = fragment(false);
    struct poulsback_context *c = context(f);
    struct bound colour15, none, tagged, base, other;
    /* the ordinary colour draw: the program a tagged one keeps its inputs of */
    blend_state(c, PIPE_MASK_RGBA, false, 0, false, 0, 0);
    colour15 = bind_draw(c);
    CHECK(colour15.instructions && colour15.iterations && !colour15.tag && colour15.draws == 1);
    CHECK(!(colour15.ispa & NO_TAG_WRITE) && (colour15.ispb & UPASSCTL) == UPASSCTL);

    /* a colour-masked draw with no query: the omitted task and NO_TAG_WRITE, as before */
    blend_state(c, 0, false, 0, false, 0, 0);
    none = bind_draw(c);
    CHECK(none.draws == 1 && !none.sinks && !none.tag);
    CHECK(!none.instructions && !none.iterations && !none.constants);
    CHECK((none.ispa & NO_TAG_WRITE) && !PASS_TYPE(none.ispa) && !(none.ispb & (UPASSCTL | VIS)));
    base = unqueried(c);
    same_as_unqueried(&none, &base);
    CHECK(none.ispa == base.ispa && none.ispb == base.ispb);

    /* an active query: the draw keeps its tag, with a program */
    c->query_active = (struct poulsback_query *)&fake_query;
    tagged = bind_draw(c);
    CHECK(tagged.draws == 1 && !tagged.sinks && tagged.tag == 1);
    CHECK(tagged.instructions >= 3 && tagged.id && !tagged.phase2);
    CHECK(tagged.iterations == colour15.iterations && tagged.constants == colour15.constants);
    CHECK(!(tagged.ispa & NO_TAG_WRITE) && PASS_TYPE(tagged.ispa) == 0);
    CHECK((tagged.ispb & UPASSCTL) == 0 && (tagged.ispb & VIS) == 8u);
    /* nothing else of the ISP words moves */
    CHECK((tagged.ispa ^ none.ispa) == TAGGED_ISPA && (tagged.ispb ^ none.ispb) == 8u);
    CHECK(!memcmp(tagged.rest, none.rest, sizeof(tagged.rest)));
    /* a counter taken earlier in the frame is the draw's */
    c->query_vistest = 3;
    other = bind_draw(c);
    CHECK(other.tag == 1 && (other.ispb & VIS) == (8u | 2u));
    c->query_vistest = 0;

    /* a paused query counts nothing: a helper's blit draws as without one */
    c->query_paused = true;
    other = bind_draw(c);
    CHECK(!other.tag && !other.sinks);
    same_as_unqueried(&other, &base);
    CHECK((other.ispa & NO_TAG_WRITE) && other.ispb == none.ispb);
    c->query_paused = false;

    /* a query ended: the key is back to the draw's alone */
    c->query_active = NULL;
    other = bind_draw(c);
    CHECK(!other.tag);
    same_as_unqueried(&other, &base);

    /* the other keys that write no colour take the same program */
    c->query_active = (struct poulsback_query *)&fake_query;
    blend_state(c, PIPE_MASK_RGBA, true, PIPE_LOGICOP_NOOP, false, 0, 0);
    {
        const struct bound logic = bind_draw(c);
        CHECK(logic.tag == 1 && logic.instructions == tagged.instructions &&
              !memcmp(logic.words, tagged.words, sizeof(tagged.words)));
        CHECK(!(logic.ispa & NO_TAG_WRITE) && !(logic.ispb & UPASSCTL));
    }
    blend_state(c, PIPE_MASK_RGBA, false, 0, true, PIPE_BLENDFACTOR_ZERO, PIPE_BLENDFACTOR_ONE);
    {
        const struct bound zero_one = bind_draw(c);
        CHECK(zero_one.tag == 1 && zero_one.instructions == tagged.instructions &&
              !memcmp(zero_one.words, tagged.words, sizeof(tagged.words)));
        CHECK(!(zero_one.ispa & NO_TAG_WRITE) && !(zero_one.ispb & UPASSCTL));
    }
    /* without a query they are the omitted task */
    c->query_active = NULL;
    other = bind_draw(c);
    CHECK(!other.instructions && !other.tag);

    /* draws that write colour keep the key and the program of a draw without a query; the
     * query's counter is in ISPB alone */
    c->query_active = (struct poulsback_query *)&fake_query;
    for (unsigned form = 0; form < 5; form++) {
        struct bound with, without;
        switch (form) {
        case 0:
            blend_state(c, PIPE_MASK_RGBA, false, 0, false, 0, 0);
            break;
        case 1:
            blend_state(c, PIPE_MASK_RGB, false, 0, false, 0, 0);
            break;
        case 2:
            blend_state(c, PIPE_MASK_A, false, 0, false, 0, 0);
            break;
        case 3:
            blend_state(c, PIPE_MASK_RGBA, false, 0, true, PIPE_BLENDFACTOR_SRC_ALPHA,
                        PIPE_BLENDFACTOR_INV_SRC_ALPHA);
            break;
        default:
            blend_state(c, PIPE_MASK_RGBA, true, PIPE_LOGICOP_COPY, false, 0, 0);
            break;
        }
        with = bind_draw(c);
        without = unqueried(c);
        CHECK(with.draws == 1 && !with.tag && with.instructions && !(with.ispa & NO_TAG_WRITE));
        same_as_unqueried(&with, &without);
        CHECK(with.ispb == (without.ispb | 8u));
    }
    free(c);
    poulsback_fragment_destroy(f);
}

/* The depth and stencil words do not move under a query: the compare function and a depth
 * write stay as the draw alone has them (a masked draw with depth writes on keeps its tag and
 * writes depth, the depth value unchanged), and a two-sided stencil keeps BF-ISPB = ISPB. */
static void depth_and_stencil(void)
{
    static const unsigned funcs[] = {PIPE_FUNC_LESS, PIPE_FUNC_ALWAYS, PIPE_FUNC_GREATER};
    struct poulsback_fragment *f = fragment(false);
    struct poulsback_context *c = context(f);
    struct pipe_depth_stencil_alpha_state *z = &states[DEPTH].u.depth;
    struct bound none, tagged;
    blend_state(c, 0, false, 0, false, 0, 0);
    for (unsigned write = 0; write < 2; write++)
        for (unsigned i = 0; i < ARRAY_SIZE(funcs); i++) {
            z->depth_writemask = write;
            z->depth_func = funcs[i];
            c->state_serial++;
            c->query_active = NULL;
            none = bind_draw(c);
            c->query_active = (struct poulsback_query *)&fake_query;
            tagged = bind_draw(c);
            CHECK(!none.tag && !none.instructions && (none.ispa & NO_TAG_WRITE));
            CHECK(tagged.tag == 1 && tagged.instructions >= 3 && PASS_TYPE(tagged.ispa) == 0);
            /* the compare function and the depth write are the draw's, bit for bit */
            CHECK((tagged.ispa ^ none.ispa) == TAGGED_ISPA && (tagged.ispb ^ none.ispb) == 8u);
            CHECK((tagged.ispa >> 22 & 7u) == funcs[i]);
            CHECK(!(tagged.ispa & NO_DEPTH_WRITE) == !!write);
            CHECK(tagged.groups == none.groups);
            CHECK(!memcmp(tagged.rest, none.rest, sizeof(none.rest)));
        }
    /* a two-sided stencil, a depth write on */
    z->depth_writemask = true;
    z->depth_func = PIPE_FUNC_LESS;
    z->stencil[0] = (struct pipe_stencil_state){.enabled = 1,
                                                .func = PIPE_FUNC_ALWAYS,
                                                .valuemask = 0xff,
                                                .writemask = 0xff,
                                                .fail_op = PIPE_STENCIL_OP_KEEP,
                                                .zfail_op = PIPE_STENCIL_OP_KEEP,
                                                .zpass_op = PIPE_STENCIL_OP_REPLACE};
    z->stencil[1] = (struct pipe_stencil_state){.enabled = 1,
                                                .func = PIPE_FUNC_LESS,
                                                .valuemask = 0x0f,
                                                .writemask = 0xf0,
                                                .fail_op = PIPE_STENCIL_OP_INCR,
                                                .zfail_op = PIPE_STENCIL_OP_KEEP,
                                                .zpass_op = PIPE_STENCIL_OP_DECR};
    c->stencil_ref.ref_value[0] = 0x55;
    c->stencil_ref.ref_value[1] = 0x33;
    c->state_serial++;
    c->query_active = NULL;
    none = bind_draw(c);
    c->query_active = (struct poulsback_query *)&fake_query;
    tagged = bind_draw(c);
    /* ISPC and the back face's ISPC are present, and the faces differ: ISPA's two-sided bit */
    CHECK(none.groups == 0x3fu && tagged.groups == 0x3fu);
    CHECK(tagged.tag == 1 && tagged.instructions >= 3 && !(tagged.ispa & NO_TAG_WRITE));
    CHECK((tagged.ispa ^ none.ispa) == TAGGED_ISPA && (tagged.ispb ^ none.ispb) == 8u);
    /* rest: ISPC, BF-ISPA, BF-ISPB, BF-ISPC */
    CHECK(tagged.rest[0] == none.rest[0] && tagged.rest[3] == none.rest[3]);
    CHECK((tagged.rest[1] ^ none.rest[1]) == TAGGED_ISPA);
    CHECK(none.rest[2] == none.ispb && tagged.rest[2] == tagged.ispb);
    CHECK(!(tagged.rest[2] & UPASSCTL) && (tagged.rest[2] & VIS) == 8u);
    free(c);
    poulsback_fragment_destroy(f);
}

/* The depth-only sink tags through its own colour write: the key it is given has no
 * keep_tag, with a query or without, and its words are those of that route. An EMPTY program
 * writes zero there, any other its own colour. */
static void depth_sink(bool empty)
{
    struct poulsback_fragment *f = fragment(empty);
    struct poulsback_context *c = context(f);
    struct bound with, without;
    c->fb.nr_cbufs = 0;
    c->fb.cbufs[0] = (struct pipe_surface){0};
    c->depth_only_sink = c->scene_target = &sink_image;
    blend_state(c, PIPE_MASK_RGBA, false, 0, false, 0, 0);
    without = bind_draw(c);
    CHECK(without.sinks == 1 && !without.draws && !without.tag);
    CHECK(!without.instructions && (without.ispa & NO_TAG_WRITE));
    CHECK(!(without.ispb & (UPASSCTL | VIS)));
    c->query_active = (struct poulsback_query *)&fake_query;
    with = bind_draw(c);
    CHECK(with.sinks == 1 && !with.draws && !with.tag);
    CHECK(with.instructions && !with.iterations == empty && !(with.ispa & NO_TAG_WRITE));
    CHECK((with.ispb & 0xffu) == 0xf8u);
    free(c);
    poulsback_fragment_destroy(f);
}

/* An alpha test that changes colour only takes the translucent form (the key's alpha_translucent,
 * pass type 1, one phase) through gpu_fragment_bind; under an active query it needs the ISP's
 * verdict, so the same draw stays a punch-through object (pass type 4 with its second phase) and
 * its words are those of the draw without the bit. */
static void alpha_test_query(void)
{
    struct poulsback_fragment *f = fragment(false);
    struct poulsback_context *c = context(f);
    struct pipe_depth_stencil_alpha_state *z = &states[DEPTH].u.depth;
    struct bound plain, counted, base;
    blend_state(c, PIPE_MASK_RGBA, false, 0, false, 0, 0);
    z->depth_enabled = false;
    z->alpha_enabled = true;
    z->alpha_func = PIPE_FUNC_GREATER;
    z->alpha_ref_value = 0.5f;
    c->state_serial++;
    plain = bind_draw(c);
    CHECK(plain.draws == 1 && draw_translucent == 1);
    CHECK(PASS_TYPE(plain.ispa) == 1 && !plain.phase2 && plain.instructions);
    c->query_active = (struct poulsback_query *)&fake_query;
    counted = bind_draw(c);
    CHECK(counted.draws == 1 && draw_translucent == 0 && !counted.tag);
    CHECK(PASS_TYPE(counted.ispa) == 4 && counted.phase2);
    base = unqueried(c);
    CHECK(PASS_TYPE(base.ispa) == 4 && !memcmp(counted.words, base.words, sizeof(base.words)) &&
          counted.phase2 == base.phase2);
    c->query_active = NULL;
    free(c);
    poulsback_fragment_destroy(f);
}

int main(void)
{
    masked_draws();
    depth_and_stencil();
    depth_sink(true);
    depth_sink(false);
    alpha_test_query();
    printf("poulsback-query-mask: %u checks\n", checks);
    return 0;
}

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Flat shading of every colour a fragment program reads: under glShadeModel(GL_FLAT) the primary,
 * secondary and back colours all take the provoking vertex's value, not only the primary one.
 * The context's own gpu_fragment_bind binds a program that reads COL0, COL1, BFC0, BFC1 and one
 * generic varying (the back colours are what Mesa's two-sided lowering adds after the link):
 * for a smooth draw every iteration word names Gouraud (FLATSHADE 27:26 = 3); for a flat draw the
 * four colours name vertex 2 (FLATSHADE = 2) and the generic varying, which the shade model does
 * not touch, stays Gouraud. The primary colour always iterates as a colour (USECOLFLOAT, DOUTI bit
 * 20), the secondary and back colours do in a flat draw (a flat colour needs the class) and stay as
 * they were in a smooth one; the generic varying does only when the bound vertex program writes it
 * alike on every vertex (poulsback_vertex_shader_invariant: a uniform's value, also through an if
 * on a uniform or a loop with a uniform bound, or last over an attribute's), then at vertex 2 in a
 * smooth filled-triangle draw too; one that reads an attribute in any written component, or
 * comes from an if or a loop bound on one, keeps Gouraud and its plain form, and so does every
 * polygon-mode outline. The backend and the vertex compiler are real; the winsys's open-frame
 * call is wrapped. No GPU, GL or device.
 *
 * usage: poulsback-two-sided-flat */
#include "poulsback_context.c"
#include "nir_builder.h"
#include "sgx535_fs_nir.h"
#include "sgx535_vertex_nir.h"
#include <math.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

uint64_t __wrap_poulsback_ws_render_open_frame(const struct poulsback_ws_render *r);
uint64_t __wrap_poulsback_ws_render_open_frame(const struct poulsback_ws_render *r)
{
    CHECK(!r);
    return 0;
}

/* The slots in location order: the colours first, the generic varying last. */
enum { COL0, COL1, BFC0, BFC1, GENERIC, SLOTS };
static const unsigned locations[SLOTS] = {VARYING_SLOT_COL0, VARYING_SLOT_COL1, VARYING_SLOT_BFC0,
                                          VARYING_SLOT_BFC1, VARYING_SLOT_VAR0};

/* A program that adds the five inputs, so every one is read. */
static struct poulsback_fragment *fragment(nir_shader **nir)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "two-sided");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
    nir_def *sum = NULL;
    for (unsigned s = 0; s < SLOTS; s++) {
        nir_def *in =
            nir_load_interpolated_input(&b, 4, 32, bary, zero, .dest_type = nir_type_float32,
                                        .io_semantics = {.location = locations[s], .num_slots = 1});
        sum = sum ? nir_fadd(&b, sum, in) : in;
    }
    nir_store_output(&b, sum, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "two-sided flat test program");
    const char *refusal = NULL;
    struct poulsback_fragment *f = poulsback_fragment_create(SGX_USE_SGX535, b.shader, &refusal);
    CHECK(f && !refusal);
    *nir = b.shader;
    return f;
}

static struct pipe_screen screen;
static struct state states[STATE_KINDS];
static struct pipe_resource colour_image = {.format = PIPE_FORMAT_B8G8R8A8_UNORM};

static struct poulsback_context *context(struct poulsback_fragment *f)
{
    struct poulsback_context *c = calloc(1, sizeof(*c));
    CHECK(c);
    c->base.screen = &screen;
    c->fb.width = c->fb.height = 64;
    c->fb.nr_cbufs = 1;
    c->fb.cbufs[0] = (struct pipe_surface){.texture = &colour_image, .format = colour_image.format};
    for (unsigned k = 0; k < STATE_KINDS; k++)
        c->bound[k] = &states[k];
    states[FS].kind = FS;
    states[FS].u.fs.backend = f;
    states[BLEND].u.blend.rt[0].colormask = PIPE_MASK_RGBA;
    states[RASTER].u.raster =
        (struct pipe_rasterizer_state){.depth_clip_near = 1, .depth_clip_far = 1};
    return c;
}

#define USECOLFLOAT (UINT32_C(1) << 20)

/* The FLATSHADE field (27:26) of each slot's iteration word of a triangle draw, FLAT or not; the
 * colour class (USECOLFLOAT) of the colour slots, and of the generic one when it iterates at
 * vertex 2 (an invariant vertex output). */
static enum mesa_prim draw_mode = MESA_PRIM_TRIANGLES; /* shade_of's primitive */
static unsigned draw_face;                             /* shade_of's pair face (0: none) */
static uint32_t words[SLOTS];                          /* shade_of's iteration words */
static void shade_of(struct poulsback_context *c, bool flat, unsigned shade[SLOTS])
{
    const struct pipe_draw_info info = {.mode = draw_mode};
    struct poulsback_fragment_texture textures[SGX535_FS_MAX_SAMPLERS];
    const struct poulsback_frame_fragment *f;
    const char *refusal = NULL;
    uint8_t wants = 0;
    bool dirty;
    memset(textures, 0, sizeof(textures));
    c->state_serial++;
    f = gpu_fragment_bind(c, &info, textures, flat, false, 0, draw_face, 0, &wants, &dirty,
                          &refusal);
    CHECK(f && !refusal);
    CHECK(f->iteration_count == SLOTS);
    for (unsigned s = 0; s < SLOTS; s++) {
        CHECK((f->iteration[s] >> 12 & 15u) == s); /* USEISSUE TC<slot> */
        shade[s] = f->iteration[s] >> 26 & 3u;
        words[s] = f->iteration[s];
        CHECK(!!(f->iteration[s] & USECOLFLOAT) ==
              (s == GENERIC ? shade[s] == 2u : flat || s == COL0));
    }
}

/* The vertex programs of the generic varying VAR0 (POSITION an attribute, the colours not
 * written): a uniform scaled; a uniform or a literal by an if on a uniform; the attribute scaled;
 * a uniform or a literal by an if on the attribute; a uniform summed in a loop whose bound is a
 * uniform, or the attribute; a uniform times the round made in an attribute-bound loop before its
 * break and stored past it (an SSA value, no phi); xy from the uniform and zw from the attribute (partly invariant);
 * the attribute written whole, then the uniform over it; the uniform written whole, then the
 * attribute over its zw (the last store of each component decides); the attribute as it is, and with
 * 1.0 for its w. */
enum {
    UNIFORM,
    UNIFORM_BRANCH,
    ATTRIBUTE,
    ATTRIBUTE_BRANCH,
    UNIFORM_LOOP,
    ATTRIBUTE_LOOP,
    ATTRIBUTE_LOOP_VALUE,
    PARTIAL,
    LATE_UNIFORM,
    LATE_ATTRIBUTE,
    COPY,
    COPY_ONE,
    FORMS
};
static bool form_invariant(unsigned form)
{
    return form == UNIFORM || form == UNIFORM_BRANCH || form == UNIFORM_LOOP ||
           form == LATE_UNIFORM;
}
static struct poulsback_vertex_shader *vertex(unsigned form, bool *branches)
{
    static const nir_shader_compiler_options options = {0};
    static struct sgx535_vertex_nir_program p;
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "invariant");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "in");
    nir_variable *pos = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "pos");
    nir_variable *var = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "var");
    nir_variable *t = nir_local_variable_create(b.impl, glsl_vec4_type(), "t");
    nir_variable *i = nir_local_variable_create(b.impl, glsl_float_type(), "i");
    in->data.location = VERT_ATTRIB_GENERIC0;
    pos->data.location = VARYING_SLOT_POS;
    var->data.location = VARYING_SLOT_VAR0;
    nir_def *a = nir_load_var(&b, in);
    nir_def *u = nir_load_uniform(&b, 4, 32, nir_imm_int(&b, 0), .base = 0, .range = 4,
                                  .dest_type = nir_type_float32);
    nir_store_var(&b, pos, a, 0xf);
    switch (form) {
    case UNIFORM:
    case ATTRIBUTE:
        nir_store_var(&b, var, nir_fmul_imm(&b, form == UNIFORM ? u : a, 1.1), 0xf);
        break;
    case UNIFORM_BRANCH:
    case ATTRIBUTE_BRANCH:
        nir_push_if(
            &b,
            nir_flt_imm(&b, form == UNIFORM_BRANCH ? nir_channel(&b, u, 3) : nir_channel(&b, a, 2),
                        0.5));
        nir_store_var(&b, t, nir_fmul_imm(&b, u, 3.1), 0xf);
        nir_push_else(&b, NULL);
        nir_store_var(&b, t, nir_imm_vec4(&b, 0.1f, 1.1f, 2.1f, 3.1f), 0xf);
        nir_pop_if(&b, NULL);
        nir_store_var(&b, var, nir_load_var(&b, t), 0xf);
        break;
    case UNIFORM_LOOP:
    case ATTRIBUTE_LOOP:
        nir_store_var(&b, t, nir_imm_vec4(&b, 0.1f, 1.1f, 2.1f, 3.1f), 0xf);
        nir_store_var(&b, i, nir_imm_float(&b, 0.0f), 1);
        nir_push_loop(&b);
        nir_break_if(
            &b, nir_fge(&b, nir_load_var(&b, i), nir_channel(&b, form == UNIFORM_LOOP ? u : a, 3)));
        nir_store_var(&b, t, nir_fadd(&b, nir_load_var(&b, t), u), 0xf);
        nir_store_var(&b, i, nir_fadd_imm(&b, nir_load_var(&b, i), 1.0), 1);
        nir_pop_loop(&b, NULL);
        nir_store_var(&b, var, nir_load_var(&b, t), 0xf);
        break;
    case ATTRIBUTE_LOOP_VALUE: {
        /* float out; loop { x = u.x * i; if (i >= a.w) break; i += 1 } out = x: x is made in the
         * loop before its break and stored past it with no phi (SSA through
         * nir_convert_from_ssa), the value of the round each vertex leaves at. A float output:
         * a vector would be put together past the loop, an ALU the analysis already finds
         * divergent; the components not written are constants. */
        nir_def *x = NULL;
        var->type = glsl_float_type();
        nir_store_var(&b, i, nir_imm_float(&b, 0.0f), 1);
        nir_push_loop(&b);
        x = nir_fmul(&b, nir_channel(&b, u, 0), nir_load_var(&b, i));
        nir_break_if(&b, nir_fge(&b, nir_load_var(&b, i), nir_channel(&b, a, 3)));
        nir_store_var(&b, i, nir_fadd_imm(&b, nir_load_var(&b, i), 1.0), 1);
        nir_pop_loop(&b, NULL);
        nir_store_var(&b, var, x, 0x1);
        break;
    }
    case PARTIAL:
        nir_store_var(&b, var, nir_fmul_imm(&b, u, 1.1), 0x3);
        nir_store_var(&b, var, nir_fmul_imm(&b, a, 1.1), 0xc);
        break;
    case COPY:
    case COPY_ONE:
        nir_store_var(&b, var,
                      form == COPY ? a : nir_vector_insert_imm(&b, a, nir_imm_float(&b, 1.0f), 3),
                      0xf);
        break;
    case LATE_UNIFORM:
    case LATE_ATTRIBUTE:
        nir_store_var(&b, var, nir_fmul_imm(&b, form == LATE_UNIFORM ? a : u, 1.1), 0xf);
        nir_store_var(&b, var, nir_fmul_imm(&b, form == LATE_UNIFORM ? u : a, 1.3),
                      form == LATE_UNIFORM ? 0xfu : 0xcu);
        break;
    }
    /* whether the adapter's program branches (a BR): an if whose sides are straight code
     * becomes selects (vertex_nir_adapter.c optimize), a loop with a uniform or attribute
     * bound stays and its value reaches the output through a register */
    CHECK(sgx535_nir_vertex_ir(SGX_USE_SGX535, b.shader, &p) == SGX535_VERTEX_OK);
    *branches = false;
    for (uint32_t k = 0; k < p.count; k++)
        *branches |= p.instruction[k].opcode == SGX535_VERTEX_BR;
    const char *refusal = NULL;
    struct poulsback_vertex_shader *vs =
        poulsback_vertex_shader_create(SGX_USE_SGX535, b.shader, &refusal);
    ralloc_free(b.shader);
    CHECK(vs && !refusal);
    return vs;
}

/* The generic varying's word of a smooth triangle draw under polygon modes FRONT and BACK, the
 * draw's FACE (0: both faces in one draw, else a pair's face) and CULL. */
static uint32_t polygon_word(struct poulsback_context *c, unsigned front, unsigned back,
                             unsigned face, unsigned cull)
{
    unsigned shade[SLOTS];
    struct pipe_rasterizer_state *r = &states[RASTER].u.raster;
    const struct pipe_rasterizer_state kept = *r;
    r->fill_front = front, r->fill_back = back, r->cull_face = cull;
    r->line_width = r->point_size = 1.0f;
    draw_face = face;
    shade_of(c, false, shade);
    draw_face = 0;
    *r = kept;
    return words[GENERIC];
}

/* A smooth and a flat draw under each vertex program: the colours as without one, the generic
 * varying at vertex 2 (FLATSHADE 2 with the class: the whole word 0x09d0400f, TC4) in both exactly
 * when its output is invariant in every written component, else Gouraud (0x0dc0400f); a smooth
 * line or point draw keeps Gouraud (a line's last vertex is 1, a sprite has one), and so do
 * polygon modes LINE and POINT and a two-sided draw whose back face is outlined (FILL front, LINE
 * back); a pair's filled face is routed, its outlined one is not, and a draw that culls the
 * outlined face is filled triangles alone. The if forms reach the adapter as selects; only the
 * loops branch (a value they carry is a register's, decided by its declaration's divergence and
 * the program's loops; one made in the loop and stored past it stays SSA, judged at the store). */
static void invariant_outputs(struct poulsback_context *c)
{
    for (unsigned form = 0; form < FORMS; form++) {
        bool branches;
        struct poulsback_vertex_shader *vs = vertex(form, &branches);
        const bool invariant = form_invariant(form);
        const uint32_t routed = invariant ? 0x09d0400fu : 0x0dc0400fu;
        unsigned smooth[SLOTS], flat[SLOTS];
        CHECK(branches ==
              (form == UNIFORM_LOOP || form == ATTRIBUTE_LOOP || form == ATTRIBUTE_LOOP_VALUE));
        CHECK(!!(poulsback_vertex_shader_invariant(vs) >> VARYING_SLOT_VAR0 & 1u) == invariant);
        CHECK(!(poulsback_vertex_shader_invariant(vs) >> VARYING_SLOT_POS & 1u));
        /* the attribute whole, not with a component of its own */
        CHECK((poulsback_vertex_shader_passed(vs, 1u) >> VARYING_SLOT_VAR0 & 1u) == (form == COPY));
        CHECK(!(poulsback_vertex_shader_passed(vs, ~1u) | poulsback_vertex_shader_passed(vs, 0)));
        states[VS].u.vs.gpu = vs;
        shade_of(c, false, smooth);
        CHECK(smooth[COL0] == 3u && smooth[COL1] == 3u && smooth[BFC0] == 3u &&
              smooth[BFC1] == 3u && smooth[GENERIC] == (invariant ? 2u : 3u));
        CHECK(words[GENERIC] == routed);
        for (unsigned m = 0; m < 2; m++) {
            draw_mode = m ? MESA_PRIM_POINTS : MESA_PRIM_LINES;
            shade_of(c, false, smooth);
            CHECK(words[GENERIC] == 0x0dc0400fu);
        }
        draw_mode = MESA_PRIM_TRIANGLES;
        CHECK(polygon_word(c, PIPE_POLYGON_MODE_LINE, PIPE_POLYGON_MODE_LINE, 0, PIPE_FACE_NONE) ==
              0x0dc0400fu);
        CHECK(polygon_word(c, PIPE_POLYGON_MODE_POINT, PIPE_POLYGON_MODE_POINT, 0,
                           PIPE_FACE_NONE) == 0x0dc0400fu);
        CHECK(polygon_word(c, PIPE_POLYGON_MODE_FILL, PIPE_POLYGON_MODE_LINE, 0, PIPE_FACE_NONE) ==
              0x0dc0400fu);
        CHECK(polygon_word(c, PIPE_POLYGON_MODE_FILL, PIPE_POLYGON_MODE_LINE, PIPE_FACE_FRONT,
                           PIPE_FACE_NONE) == routed);
        CHECK(polygon_word(c, PIPE_POLYGON_MODE_FILL, PIPE_POLYGON_MODE_LINE, PIPE_FACE_BACK,
                           PIPE_FACE_NONE) == 0x0dc0400fu);
        CHECK(polygon_word(c, PIPE_POLYGON_MODE_FILL, PIPE_POLYGON_MODE_LINE, 0, PIPE_FACE_BACK) ==
              routed);
        CHECK(polygon_word(c, PIPE_POLYGON_MODE_FILL, PIPE_POLYGON_MODE_FILL, 0, PIPE_FACE_NONE) ==
              routed);
        shade_of(c, true, flat);
        CHECK(flat[COL0] == 2u && flat[COL1] == 2u && flat[GENERIC] == (invariant ? 2u : 3u));
        states[VS].u.vs.gpu = NULL;
        shade_of(c, false, smooth);
        CHECK(smooth[GENERIC] == 3u); /* no vertex program: the body without the route again */
        poulsback_vertex_shader_destroy(vs);
    }
}

int main(void)
{
    nir_shader *nir;
    struct poulsback_fragment *f = fragment(&nir);
    struct poulsback_context *c = context(f);
    unsigned smooth[SLOTS], flat[SLOTS];

    /* the colours are the slots a shade model applies to: COL0 first, then the secondary and the
     * back colours the two-sided lowering reads */
    CHECK(poulsback_fragment_reads_color(f));
    shade_of(c, false, smooth);
    for (unsigned s = 0; s < SLOTS; s++)
        CHECK(smooth[s] == 3u); /* Gouraud */
    shade_of(c, true, flat);
    CHECK(flat[COL0] == 2u && flat[COL1] == 2u && flat[BFC0] == 2u && flat[BFC1] == 2u);
    CHECK(flat[GENERIC] == 3u); /* a generic varying keeps its own mode */
    /* a smooth draw after a flat one is smooth again (the body is cached by the shade model) */
    shade_of(c, false, smooth);
    for (unsigned s = 0; s < SLOTS; s++)
        CHECK(smooth[s] == 3u);
    shade_of(c, true, flat);
    CHECK(flat[BFC0] == 2u && flat[GENERIC] == 3u);
    invariant_outputs(c);

    free(c);
    poulsback_fragment_destroy(f);
    ralloc_free(nir);
    printf("poulsback-two-sided-flat: %u checks\n", checks);
    return 0;
}

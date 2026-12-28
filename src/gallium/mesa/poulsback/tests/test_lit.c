// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* LIT's power, through a real GL context of the locked Mesa on the product's screen, over the
 * capability table's kernel (test_captable_kernel.c): the specular term of LIT in ARB programs of
 * both stages and of the fixed function's lighting, which is 1 for 0 to the power of 0
 * (lit-zero-power.patch).
 *
 * The program judged is the NIR that Mesa hands to the driver. It goes once through Mesa's folding
 * and joining of arithmetic with its operands unknown, as in the backends; then the constants of the
 * draw and the attributes take the place of its loads, and constant folding computes the output.
 * The backends' own arithmetic is test_blitter_fs.c's.
 *
 * usage: poulsback-lit */
#include "test_captable.h"
#include "poulsback_public.h"
#include "nir_builder.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/ralloc.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
#include "test_gl_context.h"

/* The last shader and constants of each stage that Mesa handed to the driver. */
static nir_shader *shader[MESA_SHADER_STAGES];
static float constants[MESA_SHADER_STAGES][1024];
static void *(*create[MESA_SHADER_STAGES])(struct pipe_context *, const struct pipe_shader_state *);
static void (*set_constants)(struct pipe_context *, mesa_shader_stage, uint,
                             const struct pipe_constant_buffer *);
static void *watched(struct pipe_context *p, const struct pipe_shader_state *s,
                     mesa_shader_stage stage)
{
    CHECK(s->type == PIPE_SHADER_IR_NIR);
    ralloc_free(shader[stage]);
    shader[stage] = nir_shader_clone(NULL, s->ir.nir);
    return create[stage](p, s);
}
static void *watched_vs(struct pipe_context *p, const struct pipe_shader_state *s)
{
    return watched(p, s, MESA_SHADER_VERTEX);
}
static void *watched_fs(struct pipe_context *p, const struct pipe_shader_state *s)
{
    return watched(p, s, MESA_SHADER_FRAGMENT);
}
static void watched_constants(struct pipe_context *p, mesa_shader_stage stage, uint index,
                              const struct pipe_constant_buffer *cb)
{
    if (cb && !index) {
        CHECK(cb->user_buffer && cb->buffer_size <= sizeof(constants[stage]));
        memcpy(constants[stage], (const char *)cb->user_buffer + cb->buffer_offset,
               cb->buffer_size);
    }
    set_constants(p, stage, index, cb);
}

/* A load's value: a constant of the draw, or the attribute that DATA has at its location. */
static bool loaded(nir_builder *b, nir_intrinsic_instr *x, void *data)
{
    const float (*attributes)[4] = data;
    const float *from;
    nir_const_value value[4] = {{0}};
    if (x->intrinsic == nir_intrinsic_load_uniform) /* in dwords */
        from =
            &constants[b->shader->info.stage][nir_intrinsic_base(x) + nir_src_as_uint(x->src[0])];
    else if (x->intrinsic == nir_intrinsic_load_ubo) /* in bytes */
        from = &constants[b->shader->info.stage][nir_src_as_uint(x->src[1]) / 4];
    else if (x->intrinsic == nir_intrinsic_load_input)
        from = &attributes[nir_intrinsic_io_semantics(x).location][nir_intrinsic_component(x)];
    else
        return false;
    for (unsigned k = 0; k < x->num_components; k++)
        value[k].f32 = from[k];
    b->cursor = nir_before_instr(&x->instr);
    nir_def_replace(&x->def, nir_build_imm(b, x->num_components, 32, value));
    return true;
}
static unsigned slots(const struct glsl_type *type, bool bindless)
{
    return glsl_count_vec4_slots(type, false, bindless);
}
/* Mesa's own arithmetic, as the state tracker and the backends run it. */
static void optimize(nir_shader *s)
{
    for (bool progress = true; progress;) {
        progress = false;
        NIR_PASS(progress, s, nir_opt_copy_prop);
        NIR_PASS(progress, s, nir_opt_algebraic);
        NIR_PASS(progress, s, nir_opt_constant_folding);
        NIR_PASS(progress, s, nir_opt_dce);
    }
}
/* The last program of STAGE, folded and joined while its operands are still unknown. A power is a
 * logarithm and an exponential, as in both backends: folded whole, it would hide what they give. */
static nir_shader *program_of(mesa_shader_stage stage)
{
    static nir_shader_compiler_options options;
    nir_shader *s = nir_shader_clone(NULL, shader[stage]);
    options = *s->options;
    options.lower_fpow = true;
    s->options = &options;
    NIR_PASS(_, s, nir_lower_io, nir_var_shader_in | nir_var_shader_out, slots, 0);
    NIR_PASS(_, s, nir_lower_alu_to_scalar, NULL, NULL);
    optimize(s);
    return s;
}
/* Component 0 of the output LOCATION of S, which it frees. */
static float output(nir_shader *s, unsigned location, const float (*attributes)[4])
{
    float value = 0;
    unsigned found = 0;
    NIR_PASS(_, s, nir_shader_intrinsics_pass, loaded, nir_metadata_control_flow,
             (void *)attributes);
    optimize(s);
    nir_foreach_block(block, nir_shader_get_entrypoint(s)) nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_intrinsic)
            continue;
        nir_intrinsic_instr *x = nir_instr_as_intrinsic(instr);
        if (x->intrinsic != nir_intrinsic_store_output ||
            nir_intrinsic_io_semantics(x).location != location || nir_intrinsic_component(x) ||
            !(nir_intrinsic_write_mask(x) & 1))
            continue;
        const nir_scalar red = nir_scalar_resolved(x->src[0].ssa, 0);
        CHECK(nir_scalar_is_const(red));
        value = (float)nir_scalar_as_float(red);
        found++;
    }
    CHECK(found == 1);
    ralloc_free(s);
    return value;
}
static unsigned ops(nir_shader *s, nir_op op)
{
    unsigned n = 0;
    nir_foreach_block(block, nir_shader_get_entrypoint(s)) nir_foreach_instr(instr, block) n +=
        instr->type == nir_instr_type_alu && nir_instr_as_alu(instr)->op == op;
    return n;
}

static float power(float y, float w)
{
    y = fmaxf(y, 0);
    return y || w ? powf(y, CLAMP(w, -128.0f, 128.0f)) : 1.0f;
}
static float plain(float y, float w)
{
    return power(y, w);
}
static float folded_w(float y, float w)
{
    return power(y, w < 0.5f ? 0 : 32);
}
static float zero_y(float y, float w)
{
    return power(0, w);
}
static float step_y(float y, float w)
{
    return power(y < 0.5f, w);
}
static float reciprocal(float y, float w)
{
    return 1 / power(y, w);
}
static float reciprocal_root(float y, float w)
{
    return 1 / sqrtf(power(y, w));
}
static float square(float y, float w)
{
    return power(y, w) * power(y + 0.25f, w);
}
static float constant_w(float y, float w)
{
    return power(y, 32);
}
static float two_w(float y, float w)
{
    return power(y, 2);
}
static float one_w(float y, float w)
{
    return power(y, 1);
}

/* What stands before and after "LIT a, b;", where b is x, y, 0 and w: Mesa folds or joins each of
 * them in its own way. WANT: of y and w, for an x above 0. FRAGMENT: only that stage has the
 * instruction. MAXIMA: the program's, if it matters. */
static const struct {
    const char *before, *after;
    float (*want)(float, float);
    bool fragment;
    unsigned maxima;
} forms[] = {
    {"", "", plain},
    {"SUB c, b, 0.5; CMP b.w, c.w, 0, 32;", "", folded_w, .fragment = true},
    {"MOV b.y, 0;", "", zero_y},
    {"MOV b.y, -1;", "", zero_y},
    {"SLT b.y, b.y, 0.5;", "", step_y},
    {"MOV b.x, 1;", "RCP a.z, a.z;", reciprocal},
    {"MOV b.x, 1;", "RSQ a.z, a.z;", reciprocal_root},
    {"MOV b.x, 1;", "ADD b.y, b.y, 0.25; LIT c, b; MUL a.z, a.z, c.z;", square},
    /* a constant exponent needs no other MAX than that of y */
    {"MOV b.w, 32;", "", constant_w, .maxima = 1},
    {"MOV b.w, 2;", "", two_w, .maxima = 1},
    {"MOV b.w, 1;", "", one_w, .maxima = 1},
};
static bool near(float a, float b)
{
    return a == b || fabsf(a - b) <= 1e-4f * fabsf(b) + 1e-18f;
}
static void arb_programs(mesa_shader_stage stage)
{
    static const float x[] = {0.5f, 0, -1}, y[] = {0, -1, 0.5f, 1, 1.5f},
                       w[] = {0, -0.0f, 1, 0.25f, 40, 127.9f, 200, -2, -200};
    const bool fragment = stage == MESA_SHADER_FRAGMENT;
    const GLenum target = fragment ? GL_FRAGMENT_PROGRAM_ARB : GL_VERTEX_PROGRAM_ARB;
    static const float position[VERT_ATTRIB_MAX][4];
    GLuint program;
    GL(GenProgramsARB)(1, &program);
    GL(BindProgramARB)(target, program);
    GL(Enable)(target);
    for (unsigned k = 0; k < ARRAY_SIZE(forms); k++) {
        if (forms[k].fragment && !fragment)
            continue;
        const bool x_one = strstr(forms[k].before, "b.x");
        char text[512];
        snprintf(text, sizeof(text),
                 "%s\nTEMP a, b, c;\n%sMOV b, program.local[0]; %s\nLIT a, b; %s\n"
                 "MOV result.color, a.z;\nEND\n",
                 fragment ? "!!ARBfp1.0" : "!!ARBvp1.0",
                 fragment ? "" : "MOV result.position, vertex.position;\n", forms[k].before,
                 forms[k].after);
        GL(ProgramStringARB)(target, GL_PROGRAM_FORMAT_ASCII_ARB, (GLsizei)strlen(text), text);
        CHECK(GL(GetError)() == GL_NO_ERROR);
        for (unsigned i = 0; i < ARRAY_SIZE(x) * ARRAY_SIZE(y) * ARRAY_SIZE(w); i++) {
            const float of_x = x[i % ARRAY_SIZE(x)], of_y = y[i / ARRAY_SIZE(x) % ARRAY_SIZE(y)],
                        of_w = w[i / ARRAY_SIZE(x) / ARRAY_SIZE(y)];
            GL(ProgramLocalParameter4fARB)(target, 0, of_x, of_y, 0, of_w);
            GL(Rectf)(-1, -1, 1, 1);
            GL(Flush)();
            nir_shader *s = program_of(stage);
            CHECK(!forms[k].maxima || ops(s, nir_op_fmax) == forms[k].maxima);
            const float got = output(s, fragment ? FRAG_RESULT_COLOR : VARYING_SLOT_COL0, position),
                        want = x_one || of_x > 0 ? forms[k].want(of_y, of_w) : 0;
            if (!near(got, want)) {
                fprintf(stderr, "%s of %g %g 0 %g: %g, not %g\n", text, of_x, of_y, of_w, got,
                        want);
                exit(1);
            }
        }
    }
    GL(Disable)(target);
    GL(DeleteProgramsARB)(1, &program);
}

/* Light from the side of a vertex whose normal points away from the viewer: the light reaches it
 * (x of LIT above 0) and no highlight does (y below 0). With the shininess 0 the specular term is
 * then 1, with any other 0. The back's shininess stays another: where both are 0, Mesa has a program
 * without a power. */
static void lighting(void)
{
    static const float attributes[VERT_ATTRIB_MAX][4] = {[VERT_ATTRIB_POS] = {0, 0, 0, 1}};
    static const float normal[] = {0, 0.6f, -0.8f};
    static const float up[] = {0, 1, 0, 0}, black[] = {0, 0, 0, 1}, half[] = {0.5f, 0, 0, 1},
                       white[] = {1, 1, 1, 1};
    static const float shininess[] = {0, 1, 32};
    GL(Enable)(GL_LIGHTING);
    GL(Enable)(GL_LIGHT0);
    GL(LightModelfv)(GL_LIGHT_MODEL_AMBIENT, black);
    GL(LightModeli)(GL_LIGHT_MODEL_TWO_SIDE, GL_TRUE);
    GL(Lightfv)(GL_LIGHT0, GL_POSITION, up);
    GL(Lightfv)(GL_LIGHT0, GL_DIFFUSE, black);
    GL(Lightfv)(GL_LIGHT0, GL_SPECULAR, white);
    GL(Materialfv)(GL_FRONT_AND_BACK, GL_SPECULAR, half);
    GL(Materialf)(GL_BACK, GL_SHININESS, 5);
    GL(Normal3fv)(normal);
    for (unsigned k = 0; k < ARRAY_SIZE(shininess); k++) {
        GL(Materialf)(GL_FRONT, GL_SHININESS, shininess[k]);
        GL(Rectf)(-1, -1, 1, 1);
        GL(Flush)();
        CHECK(near(output(program_of(MESA_SHADER_VERTEX), VARYING_SLOT_COL0, attributes),
                   k ? 0 : 0.5f));
    }
    GL(Disable)(GL_LIGHTING);
    CHECK(GL(GetError)() == GL_NO_ERROR);
}

int main(void)
{
    static struct pipe_frontend_screen frontend;
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    frontend.screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(frontend.screen);
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    struct pipe_context *pipe = st->pipe;
    gl_target(64);
    create[MESA_SHADER_VERTEX] = pipe->create_vs_state;
    create[MESA_SHADER_FRAGMENT] = pipe->create_fs_state;
    set_constants = pipe->set_constant_buffer;
    pipe->create_vs_state = watched_vs;
    pipe->create_fs_state = watched_fs;
    pipe->set_constant_buffer = watched_constants;
    arb_programs(MESA_SHADER_FRAGMENT);
    arb_programs(MESA_SHADER_VERTEX);
    lighting();
    ralloc_free(shader[MESA_SHADER_VERTEX]);
    ralloc_free(shader[MESA_SHADER_FRAGMENT]);
    st_destroy_context(st);
    frontend.screen->destroy(frontend.screen);
    CHECK(!captable_held());
    return 0;
}

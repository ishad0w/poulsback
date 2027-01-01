// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The inputs a flat draw takes from each primitive's provoking vertex
 * (poulsback_vertex_shader_flat_inputs): those the vertex colours are computed from and no other
 * output reads. The programs have the dataflow of Mesa 26.3.3's
 * fixed-function vertex programs (ffvertex_prog.c with st's position transform; state values
 * are uniforms): unlit colour; a directional light with the default infinite viewer (glxgears:
 * the normal alone); the same with GL_COLOR_MATERIAL, two-sided lighting, a separate specular
 * colour and a shininess (normal and colour). A positional light or a local viewer computes the
 * colour from the position too, and so does a GLSL program's branch on it; a texture coordinate can
 * be copied from the colour input. Those shared inputs are not among them, but the split program
 * (poulsback_vertex_shader_create_split) has them all. Over inputs of two vertices its colours are
 * those of the provoking one and its other outputs those of its own, bit for bit, as NIR's constant
 * folding computes the program itself at either. A current colour (a uniform) reads no input: none
 * either. Each program also gives the matrix of its position
 * (poulsback_vertex_shader_position_matrix): the words of st's transform. No GPU, GL or device.
 *
 * usage: poulsback-flat-inputs */
#include "nir_builder.h"
#include "poulsback_nir.h"
#include "poulsback_vertex.h"
#include <stdio.h>
#include <stdlib.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

/* The elements, by input index. */
enum { POSITION, NORMAL, COLOUR, TEXCOORD };
static const unsigned attribute[] = {VERT_ATTRIB_POS, VERT_ATTRIB_NORMAL, VERT_ATTRIB_COLOR0,
                                     VERT_ATTRIB_TEX0};

enum form {
    UNLIT,
    DIRECTIONAL,          /* glxgears: material state, the normal per vertex */
    DIRECTIONAL_MATERIAL, /* colour material, two-sided, separate specular, shininess */
    POSITIONAL,           /* a light with w != 0: VPpli from the eye position */
    /* DIRECTIONAL_MATERIAL with GL_LIGHT_MODEL_LOCAL_VIEWER: the half vector from the eye */
    LOCAL_VIEWER,
    BRANCH,            /* GLSL: the colour chosen by a branch on the position */
    COLOUR_COORDINATE, /* GLSL: a texture coordinate copied from the colour input */
    CURRENT_COLOUR,    /* unlit, the colour a current value */
    FORMS
};

struct program {
    nir_builder b;
    unsigned word; /* the next uniform dword */
};

static nir_def *input(struct program *p, unsigned index, unsigned components)
{
    nir_variable *v = nir_variable_create(p->b.shader, nir_var_shader_in,
                                          glsl_vector_type(GLSL_TYPE_FLOAT, components), "in");
    v->data.location = (int)attribute[index];
    v->data.driver_location = index;
    return nir_load_var(&p->b, v);
}
static nir_def *uniform(struct program *p, unsigned components)
{
    nir_def *u = nir_load_uniform(&p->b, components, 32, nir_imm_int(&p->b, 0), .base = p->word,
                                  .range = components, .dest_type = nir_type_float32);
    p->word += 4u;
    return u;
}
static void output(struct program *p, unsigned location, nir_def *value, unsigned mask)
{
    nir_variable *v = nir_find_variable_with_location(p->b.shader, nir_var_shader_out, location);
    if (!v) {
        v = nir_variable_create(p->b.shader, nir_var_shader_out, glsl_vec4_type(), "out");
        v->data.location = (int)location;
    }
    nir_store_var(&p->b, v, nir_pad_vector(&p->b, value, 4), mask);
}
/* ffvertex_prog.c's transform of a vec4 (four uniform rows) or of a vec3 normal (three) */
static nir_def *transform(struct program *p, nir_def *v)
{
    nir_def *r = nir_fmul(&p->b, nir_channel(&p->b, v, 0), uniform(p, 4));
    for (unsigned k = 1; k < v->num_components; k++)
        r = nir_ffma(&p->b, nir_channel(&p->b, v, k), uniform(p, 4), r);
    return r;
}
static nir_def *normalize3(struct program *p, nir_def *v)
{
    v = nir_trim_vector(&p->b, v, 3);
    return nir_fmul(&p->b, v, nir_frsq(&p->b, nir_fdot3(&p->b, v, v)));
}
/* the lit coefficients: max(N.L, 0) and, with a shininess, (N.H)^shininess where N.L > 0 */
static nir_def *lit(struct program *p, nir_def *dot_l, nir_def *dot_h, nir_def *shininess)
{
    nir_def *zero = nir_imm_float(&p->b, 0.0f), *diffuse = nir_fmax(&p->b, dot_l, zero);
    if (!dot_h)
        return nir_vec2(&p->b, diffuse, zero);
    nir_def *specular = nir_fpow(&p->b, nir_fmax(&p->b, dot_h, zero), shininess);
    return nir_vec2(&p->b, diffuse, nir_bcsel(&p->b, nir_flt(&p->b, zero, dot_l), specular, zero));
}

/* *TRANSFORM_WORD: the first uniform dword of the position's matrix, by columns. */
static nir_shader *program(enum form form, unsigned *transform_word)
{
    static const nir_shader_compiler_options options = {0};
    struct program p = {nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "ff-vs")};
    nir_def *position = input(&p, POSITION, 4);
    nir_def *texcoord = input(&p, TEXCOORD, 4);
    nir_def *colour = form == CURRENT_COLOUR ? uniform(&p, 4) : input(&p, COLOUR, 4);
    output(&p, VARYING_SLOT_TEX0, form == COLOUR_COORDINATE ? colour : texcoord, 0xf);
    if (form == UNLIT || form == CURRENT_COLOUR || form == COLOUR_COORDINATE) {
        output(&p, VARYING_SLOT_COL0, colour, 0xf);
    } else if (form == BRANCH) {
        nir_def *doubled = nir_fmul_imm(&p.b, colour, 2.0f);
        nir_push_if(&p.b, nir_flt(&p.b, nir_imm_float(&p.b, 0.0f), nir_channel(&p.b, position, 0)));
        output(&p, VARYING_SLOT_COL0, colour, 0xf);
        nir_push_else(&p.b, NULL);
        output(&p, VARYING_SLOT_COL0, doubled, 0xf);
        nir_pop_if(&p.b, NULL);
    } else {
        const bool material = form == DIRECTIONAL_MATERIAL || form == LOCAL_VIEWER;
        const bool specular = form != DIRECTIONAL;
        nir_def *normal = normalize3(&p, transform(&p, input(&p, NORMAL, 3)));
        nir_def *light, *half = NULL;
        if (form == POSITIONAL)
            light = normalize3(&p, nir_fsub(&p.b, uniform(&p, 4), transform(&p, position)));
        else
            light = uniform(&p, 3); /* STATE_LIGHT_POSITION_NORMALIZED */
        if (form == LOCAL_VIEWER)
            half = normalize3(&p, nir_fsub(&p.b, light, normalize3(&p, transform(&p, position))));
        else if (specular)
            half = uniform(&p, 3); /* STATE_LIGHT_HALF_VECTOR */
        nir_def *shininess = specular ? nir_channel(&p.b, uniform(&p, 4), 0) : NULL;
        nir_def *diffuse = material ? nir_fmul(&p.b, uniform(&p, 4), colour) : uniform(&p, 4);
        nir_def *scene =
            material ? nir_ffma(&p.b, uniform(&p, 4), colour, uniform(&p, 4)) : uniform(&p, 4);
        for (unsigned side = 0; side < (material ? 2u : 1u); side++) {
            nir_def *n = side ? nir_fneg(&p.b, normal) : normal;
            nir_def *l =
                lit(&p, nir_fdot3(&p.b, n, light),
                    half ? nir_fdot3(&p.b, n, nir_trim_vector(&p.b, half, 3)) : NULL, shininess);
            nir_def *c0 = nir_ffma(&p.b, nir_channel(&p.b, l, 0), diffuse,
                                   nir_fadd(&p.b, uniform(&p, 4), scene));
            /* the alpha first (store_output_pre_lighting), then the lit RGB */
            output(&p, side ? VARYING_SLOT_BFC0 : VARYING_SLOT_COL0, diffuse, 0x8);
            output(&p, side ? VARYING_SLOT_BFC0 : VARYING_SLOT_COL0, c0, 0x7);
            if (specular)
                output(&p, side ? VARYING_SLOT_BFC1 : VARYING_SLOT_COL1,
                       nir_fmul(&p.b, nir_channel(&p.b, l, 1), uniform(&p, 4)), 0x7);
        }
    }
    *transform_word = p.word;
    output(&p, VARYING_SLOT_POS, transform(&p, position), 0xf); /* st's MVP transform */
    nir_validate_shader(p.b.shader, "flat inputs test program");
    return p.b.shader;
}

/* The vertex inputs and the uniforms (dword K: 0.5 + K / 8, but for the light's exponent all of
 * them positive) as immediates. */
static bool immediate(nir_builder *b, nir_intrinsic_instr *x, void *data)
{
    const float (*in)[4] = data;
    nir_def *v[4];
    if (x->intrinsic != nir_intrinsic_load_input && x->intrinsic != nir_intrinsic_load_uniform)
        return false;
    const bool input = x->intrinsic == nir_intrinsic_load_input;
    const unsigned base = nir_intrinsic_base(x);
    b->cursor = nir_before_instr(&x->instr);
    for (unsigned k = 0; k < x->def.num_components; k++)
        v[k] = nir_imm_float(b, input ? in[base][nir_intrinsic_component(x) + k]
                                      : 0.5f + (float)(base + k) / 8.0f);
    nir_def_replace(&x->def, nir_vec(b, v, x->def.num_components));
    return true;
}
static unsigned slots(const struct glsl_type *type, bool bindless)
{
    (void)bindless;
    return glsl_count_attribute_slots(type, false);
}
/* NIR at a vertex with the inputs IN: OUT[location][component], as folded. */
static void run(const nir_shader *nir, const float in[][4], uint32_t out[VARYING_SLOT_MAX][4])
{
    nir_shader *s = nir_shader_clone(NULL, nir);
    unsigned stores = 0;
    memset(out, 0, VARYING_SLOT_MAX * sizeof(out[0]));
    nir_lower_io_vars_to_temporaries(s, nir_shader_get_entrypoint(s), nir_var_shader_out);
    nir_lower_global_vars_to_local(s);
    nir_lower_vars_to_ssa(s);
    nir_lower_io(s, nir_var_shader_in | nir_var_shader_out, slots, 0);
    nir_shader_intrinsics_pass(s, immediate, nir_metadata_none, (void *)in);
    nir_lower_alu_to_scalar(s, NULL, NULL);
    for (bool progress = true; progress;) {
        progress = false;
        NIR_PASS(progress, s, nir_opt_constant_folding);
        NIR_PASS(progress, s, nir_opt_dead_cf);
        NIR_PASS(progress, s, nir_opt_remove_phis);
        NIR_PASS(progress, s, nir_opt_copy_prop);
        NIR_PASS(progress, s, nir_opt_dce);
    }
    nir_foreach_block(block, nir_shader_get_entrypoint(s)) nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_intrinsic ||
            nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_store_output)
            continue;
        const nir_intrinsic_instr *x = nir_instr_as_intrinsic(instr);
        for (unsigned k = 0; k < x->src[0].ssa->num_components; k++) {
            const nir_scalar v = nir_scalar_resolved(x->src[0].ssa, k);
            CHECK(nir_scalar_is_const(v) || nir_scalar_is_undef(v));
            if (nir_scalar_is_const(v))
                out[nir_intrinsic_io_semantics(x).location][nir_intrinsic_component(x) + k] =
                    nir_scalar_as_uint(v);
        }
        stores++;
    }
    CHECK(stores);
    ralloc_free(s);
}
enum { LIMIT = 7 }; /* the most dwords of a vertex: a position and three of a colour */
/* The split of NIR, VS, at a corner of a primitive whose provoking corner the light meets from
 * behind; the colours that differ between the two go into DIFFER, by location. */
static void split(const nir_shader *nir, const struct poulsback_vertex_shader *vs, uint64_t *differ)
{
    static const float own[4][4] = {
        {-3, -2, -5, 1}, {1, 2, 0.5f, 0}, {0.5f, 0.25f, 1, 1}, {3, 4, 0, 1}};
    static const float last[4][4] = {
        {2, -1, -9, 1}, {0, -3, -1, 0}, {1, 0, 0.125f, 0}, {8, 9, 0, 1}};
    const uint32_t shared = poulsback_vertex_shader_shared_inputs(vs);
    const unsigned first = poulsback_vertex_shader_inputs(vs);
    struct poulsback_vertex_shader *two = poulsback_vertex_shader_create_split(nir, vs);
    CHECK(two && poulsback_vertex_shader_inputs(two) == first + util_bitcount(shared) &&
          !poulsback_vertex_shader_shared_inputs(two));
    const uint32_t provoking = poulsback_vertex_shader_flat_inputs(two);
    float in[8][4];
    unsigned at = first;
    memcpy(in, own, sizeof(own));
    for (unsigned i = 0; i < first; i++) {
        CHECK(!(provoking & shared));
        if (provoking >> i & 1u)
            memcpy(in[i], last[i], sizeof(in[i]));
        if (shared >> i & 1u) {
            CHECK(provoking >> at & 1u);
            memcpy(in[at++], last[i], sizeof(in[i]));
        }
    }
    static uint32_t want[VARYING_SLOT_MAX][4], pv[VARYING_SLOT_MAX][4], got[VARYING_SLOT_MAX][4];
    nir_shader *s = poulsback_nir_split_colours(nir, shared, first);
    run(nir, own, want);
    run(nir, last, pv);
    run(s, in, got);
    for (unsigned l = 0; l < VARYING_SLOT_MAX; l++) {
        const bool colour = l == VARYING_SLOT_COL0 || l == VARYING_SLOT_COL1 ||
                            l == VARYING_SLOT_BFC0 || l == VARYING_SLOT_BFC1;
        CHECK(!memcmp(got[l], colour ? pv[l] : want[l], sizeof(got[l])));
        if (colour && memcmp(pv[l], want[l], sizeof(got[l])))
            *differ |= UINT64_C(1) << l;
    }
    CHECK(memcmp(pv[VARYING_SLOT_POS], want[VARYING_SLOT_POS], 16));
    ralloc_free(s);
    /* VS's limit of a vertex's size is the split's */
    uint8_t components[SGX535_VERTEX_INPUTS];
    memset(components, 4, sizeof(components));
    const struct sgx535_vertex_tc fits = {VARYING_SLOT_COL0, LIMIT - 4, 0},
                                  more = {VARYING_SLOT_COL0, LIMIT - 3, 0};
    CHECK(poulsback_vertex_shader_program_biased(two, components, &fits, 1, 0, NULL, NULL));
    CHECK(!poulsback_vertex_shader_program_biased(two, components, &more, 1, 0, NULL, NULL));
    poulsback_vertex_shader_destroy(two);
}

int main(void)
{
    static const uint32_t want[FORMS] = {
        [UNLIT] = 1u << COLOUR,
        [DIRECTIONAL] = 1u << NORMAL,
        [DIRECTIONAL_MATERIAL] = 1u << NORMAL | 1u << COLOUR,
        [POSITIONAL] = 1u << NORMAL,
        [LOCAL_VIEWER] = 1u << NORMAL | 1u << COLOUR,
        [BRANCH] = 1u << COLOUR,
    };
    static const uint32_t shared[FORMS] = {
        [POSITIONAL] = 1u << POSITION,
        [LOCAL_VIEWER] = 1u << POSITION,
        [BRANCH] = 1u << POSITION,
        [COLOUR_COORDINATE] = 1u << COLOUR,
    };
    uint64_t differ = 0;
    for (enum form form = 0; form < FORMS; form++) {
        unsigned word;
        nir_shader *nir = program(form, &word);
        const char *refusal = NULL;
        struct poulsback_vertex_shader *vs =
            poulsback_vertex_shader_create(SGX_USE_SGX535, nir, &refusal);
        CHECK(vs && !refusal);
        poulsback_vertex_shader_limit_outputs(vs, LIMIT);
        const uint32_t got = poulsback_vertex_shader_flat_inputs(vs);
        if (got != want[form])
            fprintf(stderr, "form %u: flat inputs 0x%x, want 0x%x\n", form, got, want[form]);
        CHECK(got == want[form]);
        CHECK(poulsback_vertex_shader_shared_inputs(vs) == shared[form]);
        if (poulsback_vertex_shader_shared_inputs(vs))
            split(nir, vs, &differ);
        float cb0[128], m[4][5];
        for (unsigned k = 0; k < 128; k++)
            cb0[k] = (float)k;
        const int position = poulsback_vertex_shader_position_matrix(vs, cb0, sizeof(cb0), m);
        CHECK(position == POSITION);
        for (unsigned k = 0; k < 20; k++)
            CHECK(m[k / 5][k % 5] == (k % 5 < 4 ? (float)(word + 4 * (k % 5) + k / 5) : 0.0f));
        CHECK(poulsback_vertex_shader_position_matrix(vs, cb0, 4u * (word + 15u), m) == -1);
        poulsback_vertex_shader_destroy(vs);
        ralloc_free(nir);
    }
    CHECK(differ == (VARYING_BIT_COL0 | VARYING_BIT_COL1 | VARYING_BIT_BFC0 | VARYING_BIT_BFC1));
    printf("poulsback-flat-inputs: %u checks\n", checks);
    return 0;
}

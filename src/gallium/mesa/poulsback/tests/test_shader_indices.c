// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Indexed uniform reads as selects (nir_uniform_selects.h), CPU only.
 *
 * Each case reads an int table in the uniform space (or a vec4 table of UBO 0) at an affine
 * index of a uniform int: a positive bias on a signed base, either multiplier sign, arithmetic
 * that wraps at 32 bits (a stride that does not divide 2^32 and one that does), coefficients
 * that overflow 64 bits, and a base whose bound proves no wrap. The selects must hold every
 * element the index can reach in range: the NIR before and after the pass, run by Mesa's own
 * constant evaluator, read the same element at each index; the element counts pin the cost.
 * Most cases are shaped as the product's fragment NIR, without uniform variables. Reads at an index
 * a loop counts keep its stride, and with READS_CONDITION only a branch condition's become selects.
 * An integer array of a struct in UBO 0 never selects the struct's floats, and stays a load where
 * no variable tells its layout.
 *
 * Texture size queries (fs_nir.c): a query names its texture by texture_index, not the sampler
 * field, which differs here; the units' textures differ in size. The queried unit must be among
 * the draw's units whether or not the program also samples it, so the draw captures its texture
 * and returns its size; a texture chosen at run time is refused by name.
 *
 * usage: poulsback-shader-indices */
#include "poulsback_fragment.h"
#include "nir_builder.h"
#include "nir_constant_expressions.h"
#include "nir_uniform_selects.h"
#include "sgx535_fs_nir.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)
static unsigned checks;

static const nir_shader_compiler_options options = {0};

/* The uniform space (the index in dword 0, the int table at 4) and UBO 0's dwords. */
#define TABLE 4u
static uint32_t uniforms[512], ubo[64];

/* The four words S stores to its colour, its single block run on Mesa's constant evaluator. */
static void run(nir_shader *s, uint32_t out[4])
{
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    nir_index_ssa_defs(impl);
    nir_const_value(*v)[NIR_MAX_VEC_COMPONENTS] = calloc(impl->ssa_alloc, sizeof(*v));
    CHECK(v);
    nir_foreach_block(block, impl)
    {
        nir_foreach_instr(instr, block)
        {
            if (instr->type == nir_instr_type_load_const) {
                const nir_load_const_instr *l = nir_instr_as_load_const(instr);
                memcpy(v[l->def.index], l->value, l->def.num_components * sizeof(l->value[0]));
            } else if (instr->type == nir_instr_type_alu) {
                const nir_alu_instr *x = nir_instr_as_alu(instr);
                const nir_op_info *info = &nir_op_infos[x->op];
                nir_const_value src[NIR_ALU_MAX_INPUTS][NIR_MAX_VEC_COMPONENTS], *srcs[4];
                unsigned bits = x->def.bit_size;
                for (unsigned k = 0; k < info->num_inputs; k++) {
                    const unsigned n =
                        info->input_sizes[k] ? info->input_sizes[k] : x->def.num_components;
                    for (unsigned c = 0; c < n; c++)
                        src[k][c] = v[x->src[k].src.ssa->index][x->src[k].swizzle[c]];
                    srcs[k] = src[k];
                    if (!nir_alu_type_get_type_size(info->input_types[k]))
                        bits = x->src[k].src.ssa->bit_size;
                }
                nir_eval_const_opcode(x->op, v[x->def.index], NULL, x->def.num_components, bits,
                                      srcs, 0);
            } else if (instr->type == nir_instr_type_intrinsic) {
                const nir_intrinsic_instr *x = nir_instr_as_intrinsic(instr);
                if (x->intrinsic == nir_intrinsic_store_output) {
                    for (unsigned c = 0; c < 4; c++)
                        out[c] = v[x->src[0].ssa->index][c].u32;
                    continue;
                }
                CHECK(x->intrinsic == nir_intrinsic_load_uniform ||
                      x->intrinsic == nir_intrinsic_load_ubo);
                const bool block_read = x->intrinsic == nir_intrinsic_load_ubo;
                const uint32_t offset = v[x->src[block_read].ssa->index][0].u32;
                for (unsigned c = 0; c < x->def.num_components; c++) {
                    const uint32_t word =
                        block_read ? offset / 4u + c : (uint32_t)nir_intrinsic_base(x) + offset + c;
                    CHECK(word < (block_read ? ARRAY_SIZE(ubo) : ARRAY_SIZE(uniforms)));
                    v[x->def.index][c].u32 = block_read ? ubo[word] : uniforms[word];
                }
            } else {
                CHECK(!"an instruction the evaluator does not run");
            }
        }
    }
    free(v);
}

enum form {
    BIAS,        /* k + 3 */
    BIAS_PAIRS,  /* 2k + 3 */
    NEGATIVE,    /* 7 - 2k */
    WRAP_3,      /* 3k + 1, 3k wrapping at 32 bits */
    WRAP_4,      /* 4k + 1 */
    PROVEN,      /* 3 (k & 3) + 1 */
    PROVEN_BIAS, /* umin(k, 4) + 3 */
    OVERFLOW,    /* k * 2^64 + 2 by four products of 2^16 */
    UBO_BIAS,    /* vec4s of UBO 0 at bytes 16..79: 16k + 32 */
    STRUCT_C,    /* struct { float a; vec3 b; int c; } s[3]: s[k].c, 5k + 4 */
    IVEC3,       /* ivec3 t[4]: t[k], 3k */
    BIG_BIAS,    /* int t[194]: k + 3, 194 elements from 0 */
    BIG_WRAP_3,  /* int t[300]: 3k + 1, 300 elements at the power-of-two step 1, 100 at 3 */
};
/* FORM's table: dwords and components a read takes. */
static unsigned table_words(enum form form)
{
    return form == STRUCT_C     ? 15
           : form == IVEC3      ? 12
           : form == BIG_BIAS   ? 194
           : form == BIG_WRAP_3 ? 300
                                : 8;
}

static nir_def *index_of(nir_builder *b, enum form form, nir_def *k)
{
    switch (form) {
    case BIAS:
        return nir_iadd_imm(b, k, 3);
    case BIAS_PAIRS:
        return nir_iadd_imm(b, nir_imul_imm(b, k, 2), 3);
    case NEGATIVE:
        return nir_iadd_imm(b, nir_imul_imm(b, k, -2), 7);
    case WRAP_3:
        return nir_iadd_imm(b, nir_imul_imm(b, k, 3), 1);
    case WRAP_4:
        return nir_iadd_imm(b, nir_imul_imm(b, k, 4), 1);
    case PROVEN:
        return nir_iadd_imm(b, nir_imul_imm(b, nir_iand_imm(b, k, 3), 3), 1);
    case PROVEN_BIAS:
        return nir_iadd_imm(b, nir_umin(b, k, nir_imm_int(b, 4)), 3);
    case OVERFLOW: {
        nir_def *product = k;
        for (unsigned n = 0; n < 4; n++)
            product = nir_imul(b, product, nir_imm_int(b, 0x10000));
        return nir_iadd_imm(b, product, 2);
    }
    case UBO_BIAS:
        return nir_iadd_imm(b, nir_imul_imm(b, k, 16), 32);
    case STRUCT_C:
        return nir_iadd_imm(b, nir_imul_imm(b, k, 5), 4);
    case IVEC3:
        return nir_imul_imm(b, k, 3);
    case BIG_BIAS:
        return nir_iadd_imm(b, k, 3);
    case BIG_WRAP_3:
        return nir_iadd_imm(b, nir_imul_imm(b, k, 3), 1);
    }
    return k;
}

/* A fragment shader that reads its table at FORM's index of the uniform int in dword 0; with
 * LAYOUT its uniform variables (an int table of the same words), without it none, as the
 * product's fragment finalize_nir leaves the NIR (poulsback_nir.c). */
static nir_shader *index_shader(enum form form, bool layout)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "index");
    nir_def *zero = nir_imm_int(&b, 0), *colour;
    const unsigned words = table_words(form), n = form == IVEC3 ? 3 : 1;
    if (layout) {
        nir_variable_create(b.shader, nir_var_uniform, glsl_int_type(), "k")->data.driver_location =
            0;
        nir_variable_create(b.shader, nir_var_uniform, glsl_array_type(glsl_int_type(), words, 0),
                            "table")
            ->data.driver_location = TABLE;
    }
    nir_def *index = index_of(
        &b, form,
        nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_int32));
    if (form == UBO_BIAS) {
        colour = nir_fadd_imm(&b,
                              nir_load_ubo(&b, 4, 32, zero, index, .align_mul = 16,
                                           .align_offset = 0, .range_base = 16, .range = 64),
                              0.0);
    } else {
        nir_def *element =
            nir_i2f32(&b, nir_load_uniform(&b, n, 32, index, .base = TABLE, .range = words,
                                           .dest_type = nir_type_int32));
        colour = nir_vec4(&b, nir_channel(&b, element, 0), nir_channel(&b, element, n == 3 ? 1 : 0),
                          nir_channel(&b, element, n == 3 ? 2 : 0), nir_imm_float(&b, 1));
    }
    nir_store_output(&b, colour, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "index fixture");
    return b.shader;
}

/* The loads at a constant offset S holds. */
static unsigned direct_loads(nir_shader *s)
{
    unsigned n = 0;
    nir_foreach_block(block, nir_shader_get_entrypoint(s))
    {
        nir_foreach_instr(instr, block)
        {
            if (instr->type != nir_instr_type_intrinsic)
                continue;
            const nir_intrinsic_instr *x = nir_instr_as_intrinsic(instr);
            n += (x->intrinsic == nir_intrinsic_load_uniform && nir_intrinsic_base(x) == TABLE &&
                  nir_src_is_const(x->src[0])) ||
                 (x->intrinsic == nir_intrinsic_load_ubo && nir_src_is_const(x->src[1]));
        }
    }
    return n;
}

static void uniform_selects_reach(void)
{
    static const struct {
        enum form form;
        bool layout;
        unsigned elements;
        int32_t k[8];
        unsigned ks;
    } cases[] = {
        /* the offsets 0..7: elements below the bias for a negative k */
        {BIAS, true, 8, {-3, -2, -1, 0, 1, 2, 3, 4}, 8},
        {BIAS, false, 8, {-3, -2, -1, 0, 1, 2, 3, 4}, 8},
        {BIAS_PAIRS, false, 4, {-1, 0, 1, 2}, 4},
        {NEGATIVE, false, 4, {0, 1, 2, 3}, 4},
        /* 3k wraps to 0x...: offsets 1, 4, 7, then 0, 3 and 2 off the stride; with the layout
         * every element */
        {WRAP_3, true, 8, {0, 1, 2, 0x55555555, 0x55555556, (int32_t)0xaaaaaaabu}, 6},
        /* without (fragment NIR): the stride, a wrap needing an index outside t[] */
        {WRAP_3, false, 3, {0, 1, 2}, 3},
        {STRUCT_C, false, 3, {0, 1, 2}, 3},
        {IVEC3, false, 4, {0, 1, 2, 3}, 4},
        /* a wrap keeps the residue modulo 4: still the two elements 1 and 5 */
        {WRAP_4, false, 2, {0, 1, 0x40000000, 0x40000001}, 4},
        /* k & 3 bounds the base, no wrap: the stride's three elements */
        {PROVEN, false, 3, {0, 1, 2, 4, 5, 6}, 6},
        /* umin(k, 4) is 0..4: the bias holds, the elements 3..7 only */
        {PROVEN_BIAS, false, 5, {0, 1, 2, 3, 4, -1}, 6},
        {OVERFLOW, true, 8, {1, -5, 0x12345, 0}, 4},
        {UBO_BIAS, false, 4, {-1, 0, 1, 2}, 4},
        /* past the element limit: a load (k = -3 reads element 0, below the bias) */
        {BIG_BIAS, false, 0, {-3, -1, 0, 190}, 4},
        /* the power-of-two step past the limit: the stride */
        {BIG_WRAP_3, true, 100, {0, 1, 50, 99}, 4},
    };
    for (unsigned w = 0; w < 64u; w++) {
        uniforms[w] = 100u + w;
        ubo[w] = 0x3f800000u + w * 0x10000u;
    }
    for (unsigned c = 0; c < ARRAY_SIZE(cases); c++) {
        nir_shader *shader = index_shader(cases[c].form, cases[c].layout),
                   *reference = nir_shader_clone(NULL, shader);
        bool progress = uniform_selects(
            shader, cases[c].form == UBO_BIAS ? READS_ALL : READS_INTEGER, false, NULL);
        nir_validate_shader(shader, "after uniform_selects");
        CHECK(progress == !!cases[c].elements && direct_loads(shader) == cases[c].elements);
        for (unsigned n = 0; n < cases[c].ks; n++) {
            uint32_t want[4], got[4];
            uniforms[0] = (uint32_t)cases[c].k[n];
            run(reference, want);
            run(shader, got);
            if (memcmp(want, got, sizeof(want)))
                fprintf(stderr, "form %u k %d: element %08x, the selects read %08x\n",
                        cases[c].form, cases[c].k[n], want[0], got[0]);
            CHECK(!memcmp(want, got, sizeof(want)));
        }
        ralloc_free(reference);
        ralloc_free(shader);
    }
}

/* struct { float a; sampler2D t; int n[N]; float b; } at UBO 0's dword 40, n read by the vertex
 * stage: at k, at a k of at most 6 (which is b), at 3k (which may wrap: every integer), and at 3k +
 * 2 where the integers are too many and the stride of three stays, which reaches a. The draw
 * converts a dword read as an integer for all its reads, so neither a nor b may be a select. The
 * variable is the last of 41. Without it the read stays a load, which the adapter refuses. */
static void struct_integer_selects(void)
{
    static const struct {
        unsigned n, mul, add, most, elements;
    } reads[] = {{6, 1, 0, 0, 6}, {6, 1, 0, 6, 6}, {6, 3, 0, 0, 6}, {300, 3, 2, 0, 100}};
    for (unsigned form = 0; form < 2u * ARRAY_SIZE(reads); form++) {
        const unsigned n = reads[form / 2u].n, first = 40u + 1u;
        const bool layout = !(form & 1u);
        const glsl_struct_field fields[] = {
            {.type = glsl_float_type(), .name = "a"},
            {.type = glsl_sampler_type(GLSL_SAMPLER_DIM_2D, false, false, GLSL_TYPE_FLOAT),
             .name = "t"},
            {.type = glsl_array_type(glsl_int_type(), n, 0), .name = "n"},
            {.type = glsl_float_type(), .name = "b"}};
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "struct");
        nir_def *zero = nir_imm_int(&b, 0);
        for (unsigned k = 0; k < 40u + layout; k++)
            nir_variable_create(b.shader, nir_var_uniform,
                                k < 40u ? glsl_int_type() : glsl_struct_type(fields, 4, "S", false),
                                "u")
                ->data.driver_location = k;
        nir_def *k = nir_load_ubo(&b, 1, 32, zero, zero, .align_mul = 4, .align_offset = 0,
                                  .range_base = 0, .range = 4);
        if (reads[form / 2u].most)
            k = nir_umin(&b, k, nir_imm_int(&b, (int)reads[form / 2u].most));
        nir_def *offset = nir_iadd_imm(&b, nir_imul_imm(&b, k, 4 * (int)reads[form / 2u].mul),
                                       4 * (first + reads[form / 2u].add));
        nir_def *value = nir_load_ubo(&b, 1, 32, zero, offset, .align_mul = 4, .align_offset = 0,
                                      .range_base = 160, .range = 4u * (n + 2u));
        nir_store_output(&b, nir_i2f32(&b, value), zero, .write_mask = 1,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = VARYING_SLOT_POS, .num_slots = 1});
        b.shader->info.io_lowered = true;
        CHECK(uniform_selects(b.shader, READS_INTEGER, false, NULL) == layout);
        nir_validate_shader(b.shader, "after uniform_selects of a struct");
        unsigned elements = 0;
        nir_foreach_block(block, nir_shader_get_entrypoint(b.shader))
        {
            nir_foreach_instr(instr, block)
            {
                if (instr->type != nir_instr_type_intrinsic)
                    continue;
                const nir_intrinsic_instr *x = nir_instr_as_intrinsic(instr);
                if (x->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(x->src[1]) ||
                    !nir_src_as_uint(x->src[1]))
                    continue;
                const unsigned word = nir_src_as_uint(x->src[1]) / 4u;
                CHECK(word >= first && word < first + n);
                elements++;
            }
        }
        CHECK(elements == (layout ? reads[form / 2u].elements : 0u));
        ralloc_free(b.shader);
    }
}

/* Reads in a loop, as Mesa leaves them: the index is no product but a phi of its own, byte 16
 * and 32 more each round (even forms), or 32 times the next round's number (odd ones). The selects
 * are the elements of that stride, not every dword, which they are when the strides are left
 * unused. With READS_CONDITION only the table the loop's condition reads becomes selects, up to
 * 192 elements. */
static void loop_selects(void)
{
    for (unsigned form = 0; form < 6u; form++) {
        const bool rounds = form & 1u;
        const unsigned elements = form < 2u ? 4u : form < 4u ? 192u : 193u;
        const uint32_t bytes = 32u * elements;
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "loop");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_variable *at = nir_local_variable_create(b.impl, glsl_int_type(), "at"),
                     *round = nir_local_variable_create(b.impl, glsl_int_type(), "round"),
                     *sum = nir_local_variable_create(b.impl, glsl_float_type(), "sum");
        nir_store_var(&b, at, nir_imm_int(&b, rounds ? 0 : 16), 1);
        nir_store_var(&b, round, zero, 1);
        nir_store_var(&b, sum, nir_imm_float(&b, 0), 1);
        nir_push_loop(&b);
        nir_def *offset = nir_load_var(&b, at), *value[2];
        for (unsigned table = 0; table < 2u; table++)
            value[table] = nir_load_ubo(&b, 1, 32, zero, nir_iadd_imm(&b, offset, table * bytes),
                                        .align_mul = 4, .align_offset = 0,
                                        .range_base = table * bytes, .range = bytes);
        nir_break_if(&b, nir_flt_imm(&b, value[0], 0.5));
        nir_store_var(&b, sum, nir_fadd(&b, nir_load_var(&b, sum), value[1]), 1);
        nir_store_var(&b, round, nir_iadd_imm(&b, nir_load_var(&b, round), 1), 1);
        nir_store_var(&b, at,
                      rounds ? nir_imul_imm(&b, nir_load_var(&b, round), 32)
                             : nir_iadd_imm(&b, offset, 32),
                      1);
        nir_pop_loop(&b, NULL);
        nir_store_output(&b, nir_load_var(&b, sum), zero, .write_mask = 1,
                         .src_type = nir_type_float32,
                         .io_semantics = {.location = VARYING_SLOT_POS, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_lower_vars_to_ssa(b.shader);
        nir_opt_copy_prop(b.shader);
        nir_opt_dce(b.shader);
        nir_shader *all = nir_shader_clone(NULL, b.shader),
                   *plain = nir_shader_clone(NULL, b.shader);
        bool strided = false;
        CHECK(uniform_selects(plain, READS_ALL, false, &strided) == (elements == 4u));
        CHECK(strided == (elements <= SELECT_ELEMENTS));
        CHECK(direct_loads(plain) == (elements == 4u ? 2u * bytes / 4u : 0u));
        ralloc_free(plain);
        CHECK(uniform_selects(b.shader, READS_CONDITION, true, NULL) ==
              (elements <= SELECT_ELEMENTS));
        nir_validate_shader(b.shader, "after uniform_selects in a loop");
        CHECK(direct_loads(b.shader) == (elements <= SELECT_ELEMENTS ? elements : 0u));
        CHECK(uniform_selects(all, READS_ALL, true, NULL) == (elements <= SELECT_ELEMENTS));
        CHECK(direct_loads(all) == (elements <= SELECT_ELEMENTS ? 2u * elements : 0u));
        ralloc_free(all);
        ralloc_free(b.shader);
    }
}

/* A phi that is no loop's: 6, or 2k for a k of at most 2. Its bound holds beside its stride: of the
 * 200 elements it selects among 0, 2, 4 and 6, and without the stride among 0 to 6. */
static void bounded_phi_selects(void)
{
    for (unsigned strides = 0; strides < 2u; strides++) {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "phi");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *k =
            nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_int32);
        nir_push_if(&b, nir_ieq_imm(&b, k, 7));
        nir_def *constant = nir_imm_int(&b, 6);
        nir_push_else(&b, NULL);
        nir_def *twice = nir_imul_imm(&b, nir_umin(&b, k, nir_imm_int(&b, 2)), 2);
        nir_pop_if(&b, NULL);
        nir_def *offset = nir_imul_imm(&b, nir_if_phi(&b, constant, twice), 4);
        nir_def *value = nir_load_ubo(&b, 1, 32, zero, offset, .align_mul = 4, .align_offset = 0,
                                      .range_base = 0, .range = 800);
        nir_store_output(&b, value, zero, .write_mask = 1, .src_type = nir_type_float32,
                         .io_semantics = {.location = VARYING_SLOT_POS, .num_slots = 1});
        b.shader->info.io_lowered = true;
        bool strided = false;
        CHECK(uniform_selects(b.shader, READS_ALL, strides, &strided) && strided);
        nir_validate_shader(b.shader, "after uniform_selects of a phi");
        CHECK(direct_loads(b.shader) == (strides ? 4u : 7u));
        ralloc_free(b.shader);
    }
}

/* The fragment backend on production-shaped NIR (no uniform variables): each read is selects,
 * its elements' dwords integer SA words, none other of the table's (k + 3: all eight, element
 * 0's too; 3k + 1, s[k].c and ivec3 t[k]: the stride's). */
static void fragment_selects(void)
{
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program p;
    static const struct {
        enum form form;
        uint32_t words; /* a mask of the table's dwords */
    } cases[] = {{BIAS, 0xffu}, {WRAP_3, 0x92u}, {STRUCT_C, 0x4210u}, {IVEC3, 0xfffu}};
    for (unsigned c = 0; c < ARRAY_SIZE(cases); c++) {
        nir_shader *shader = index_shader(cases[c].form, false);
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
        CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &p) == SGX535_FS_OK);
        for (uint32_t w = 0; w < table_words(cases[c].form); w++) {
            bool found = false;
            for (uint32_t k = 0; k < p.constant_count; k++)
                found |= p.constant[k].kind == SGX535_FS_CONSTANT_UNIFORM_INT &&
                         p.constant[k].value == TABLE + w;
            CHECK(found == !!(cases[c].words >> w & 1u));
        }
        ralloc_free(shader);
    }
}

/* The fragment stage on struct { float a; int n[4]; float b; } at TABLE without its variable: n[k]
 * selects among a and b too, but a constant is kept for each kind of read, so a and b stay floats
 * beside their integer copies. The variant folded for a draw's values (sgx535_fs_nir_fold) computes
 * what the program does, zeros of either sign and 1.0 and all. */
static void struct_integer_folds(void)
{
    static struct sgx535_fs_nir ir;
    static struct sgx535_fs_program p;
    static const float floats[] = {0.0f, -0.0f, 1.0f, -3.0f};
    struct sgx535_fs_fold fold[SGX535_FS_FOLDS];
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "folds");
    nir_def *zero = nir_imm_int(&b, 0), *one = nir_imm_float(&b, 1.0f);
    nir_def *k =
        nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_int32);
    nir_def *n = nir_load_uniform(&b, 1, 32, nir_iadd_imm(&b, k, 1), .base = TABLE, .range = 6,
                                  .dest_type = nir_type_int32);
    nir_def *before = nir_load_uniform(&b, 1, 32, zero, .base = TABLE, .range = 6,
                                       .dest_type = nir_type_float32),
            *after = nir_load_uniform(&b, 1, 32, nir_imm_int(&b, 5), .base = TABLE, .range = 6,
                                      .dest_type = nir_type_float32);
    nir_def *more = nir_ilt(&b, nir_imm_int(&b, 2), n);
    nir_def *lit = nir_flt(&b, before, after);
    nir_store_output(&b,
                     nir_vec4(&b, nir_bcsel(&b, more, before, after),
                              nir_bcsel(&b, lit, nir_i2f32(&b, n), one), nir_fadd(&b, before, one),
                              nir_fadd(&b, after, one)),
                     zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "folds fixture");
    CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, b.shader, 0, &ir) == SGX535_FS_OK);
    CHECK(sgx535_fs_compile(ir.ir, ir.count, &ir.key, &p) == SGX535_FS_OK);
    unsigned kinds = 0; /* bit 0: a as a float, 1: as an integer; 2 and 3 for b */
    for (uint32_t c = 0; c < p.constant_count; c++)
        for (unsigned side = 0; side < 2u; side++)
            if (p.constant[c].value == TABLE + 5u * side)
                kinds |= (p.constant[c].kind == SGX535_FS_CONSTANT_UNIFORM       ? 1u
                          : p.constant[c].kind == SGX535_FS_CONSTANT_UNIFORM_INT ? 2u
                                                                                 : 0u)
                         << 2u * side;
    CHECK(kinds == 15u);
    const uint32_t folds = sgx535_fs_fold_candidates(ir.ir, ir.count, fold);
    unsigned both = 0;
    for (uint32_t i = 0; i < folds; i++)
        both |= fold[i].dword == TABLE ? 1u << fold[i].kind : 0u;
    CHECK(both);
    for (unsigned c = 0; c < 4u * 16u; c++) {
        uint32_t want[4], got[4], key[SGX535_FS_FOLDS];
        uniforms[0] = c & 3u;
        memcpy(&uniforms[TABLE], &floats[c >> 2 & 3u], 4);
        memcpy(&uniforms[TABLE + 5u], &floats[c >> 4], 4);
        for (unsigned w = 1; w < 5u; w++)
            uniforms[TABLE + w] = w * (c & 1u ? 1u : 3u);
        for (uint32_t i = 0; i < folds; i++) { /* as a draw's key has them */
            const uint32_t u = uniforms[fold[i].dword];
            key[i] = fold[i].kind == 1   ? u
                     : fold[i].kind == 2 ? u != 0
                     : u == 0            ? SGX535_FS_FOLD_ZERO
                     : u == fui(1.0f)    ? SGX535_FS_FOLD_ONE
                                         : 0;
        }
        nir_shader *folded = nir_shader_clone(NULL, b.shader);
        sgx535_fs_nir_fold(folded, fold, key, folds);
        nir_validate_shader(folded, "folded");
        run(b.shader, want);
        run(folded, got);
        CHECK(!memcmp(want, got, sizeof(want)));
        ralloc_free(folded);
    }
    ralloc_free(b.shader);
}

/* A float that a condition tests and that the colour is computed from as well: the variant folded for
 * its value computes what the program does, for the two values that fold (0.0 and 1.0) and for
 * others, which leave the read. */
static void float_folds(void)
{
    static struct sgx535_fs_nir ir;
    static const float floats[] = {0.0f, 1.0f, -0.0f, 0.5f, 2.0f};
    struct sgx535_fs_fold fold[SGX535_FS_FOLDS];
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "float folds");
    nir_def *zero = nir_imm_int(&b, 0);
    nir_def *value =
        nir_load_uniform(&b, 1, 32, zero, .base = TABLE, .range = 1, .dest_type = nir_type_float32);
    nir_def *on = nir_flt(&b, nir_imm_float(&b, 0.5f), value);
    nir_def *sum = nir_fadd_imm(&b, value, 3.0);
    nir_store_output(&b,
                     nir_vec4(&b, nir_bcsel(&b, on, sum, value), sum, nir_frcp(&b, value),
                              nir_bcsel(&b, on, zero, sum)),
                     zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "float folds fixture");
    CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, b.shader, 0, &ir) == SGX535_FS_OK);
    CHECK(sgx535_fs_fold_candidates(ir.ir, ir.count, fold) == 1 && fold[0].dword == TABLE &&
          !fold[0].kind);
    for (unsigned k = 0; k < ARRAY_SIZE(floats); k++) {
        const uint32_t key[SGX535_FS_FOLDS] = {k == 0   ? SGX535_FS_FOLD_ZERO
                                               : k == 1 ? SGX535_FS_FOLD_ONE
                                                        : 0};
        uint32_t want[4], got[4];
        bool reads = false;
        memcpy(&uniforms[TABLE], &floats[k], 4);
        nir_shader *folded = nir_shader_clone(NULL, b.shader);
        sgx535_fs_nir_fold(folded, fold, key, 1);
        nir_validate_shader(folded, "float folded");
        run(b.shader, want);
        run(folded, got);
        CHECK(!memcmp(want, got, sizeof(want)));
        CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, folded, 0, &ir) == SGX535_FS_OK);
        for (uint32_t i = 0; i < ir.count; i++)
            reads |= ir.ir[i].op == SGX535_FS_UNIFORM;
        CHECK(reads == !key[0]);
        ralloc_free(folded);
    }
    ralloc_free(b.shader);
}

enum query { PAIRED, QUERY_ONLY, DYNAMIC };

/* A fragment shader with the level-0 size query of FORM: PAIRED samples unit 0 and scales the
 * colour by the size of unit 2 (sampler field 0); QUERY_ONLY writes the size of unit 1 (sampler
 * field 3) and samples nothing; DYNAMIC queries unit 0 plus a uniform texture_offset. */
static nir_shader *query_shader(enum query form)
{
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "query");
    nir_def *zero = nir_imm_int(&b, 0), *colour;
    nir_tex_instr *query = nir_tex_instr_create(b.shader, form == DYNAMIC ? 2 : 1);
    query->op = nir_texop_txs;
    query->sampler_dim = GLSL_SAMPLER_DIM_2D;
    query->dest_type = nir_type_int32;
    query->texture_index = form == PAIRED ? 2 : form == QUERY_ONLY ? 1 : 0;
    query->sampler_index = form == QUERY_ONLY ? 3 : 0;
    query->src[0] = nir_tex_src_for_ssa(nir_tex_src_lod, zero);
    if (form == DYNAMIC)
        query->src[1] = nir_tex_src_for_ssa(
            nir_tex_src_texture_offset,
            nir_load_uniform(&b, 1, 32, zero, .base = 0, .range = 1, .dest_type = nir_type_int32));
    nir_def_init(&query->instr, &query->def, 2, 32);
    nir_builder_instr_insert(&b, &query->instr);
    nir_def *size = nir_i2f32(&b, &query->def);
    colour = nir_vec4(&b, nir_channel(&b, size, 0), nir_channel(&b, size, 1), nir_imm_float(&b, 0),
                      nir_imm_float(&b, 1));
    if (form == PAIRED) {
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *uv = nir_load_interpolated_input(
            &b, 2, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        nir_tex_instr *tex = nir_tex_instr_create(b.shader, 1);
        tex->op = nir_texop_tex;
        tex->sampler_dim = GLSL_SAMPLER_DIM_2D;
        tex->coord_components = 2;
        tex->dest_type = nir_type_float32;
        tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, uv);
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(&b, &tex->instr);
        colour = nir_fmul(&b, &tex->def, colour);
    }
    nir_store_output(&b, colour, zero, .write_mask = 15, .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    nir_validate_shader(b.shader, "query fixture");
    return b.shader;
}

/* How many of DRAW's constants are WORD; whether its BO list holds HANDLE. */
static unsigned constants_of(const struct poulsback_frame_fragment *draw, uint32_t word)
{
    unsigned n = 0;
    for (uint32_t k = 0; k < draw->constant_count; k++)
        n += draw->constants[k] == word;
    return n;
}
static bool lists_bo(const struct poulsback_frame_fragment *draw, uint32_t handle)
{
    for (uint32_t k = 0; k < draw->texture_bo_count; k++)
        if (draw->texture_bo[k] == handle)
            return true;
    return false;
}

static void texture_size_queries(void)
{
    static struct sgx535_fs_nir ir;
    /* the F32 sizes 64, 32 (unit 0), 24, 12 (unit 1) and 16, 8 (unit 2) */
    static const uint32_t f64 = 0x42800000u, f32 = 0x42000000u, f24 = 0x41c00000u,
                          f12 = 0x41400000u, f16 = 0x41800000u, f8 = 0x41000000u;
    struct poulsback_fragment_texture unit0 = {.width = 64, .height = 32, .depth = 1, .handle = 40},
                                      unit1 = {.width = 24, .height = 12, .depth = 1, .handle = 41},
                                      unit2 = {.width = 16, .height = 8, .depth = 1, .handle = 42};
    const char *why = NULL;
    const struct poulsback_frame_fragment *draw;
    struct poulsback_fragment *f;
    nir_shader *shader;
    struct poulsback_fragment_state state = {.key = {.colormask = 15},
                                             .isp = {.object = SGX535_ISP_TRIANGLES}};

    /* PAIRED: units 0 and 2 drawn, unit 2's size (not unit 0's, the sampler field's) */
    shader = query_shader(PAIRED);
    CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
    CHECK(ir.sampler_mask == 5u);
    for (uint32_t k = 0; k < ir.count; k++)
        CHECK(ir.ir[k].op != SGX535_FS_TEXSIZE || ir.ir[k].index == 2u);
    f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
    CHECK(f && !why && poulsback_fragment_samplers(f) == 5u);
    state.texture[0] = &unit0, state.texture[2] = &unit2;
    draw = poulsback_fragment_draw(f, &state, &why);
    CHECK(draw && !why);
    CHECK(constants_of(draw, f16) == 1 && constants_of(draw, f8) == 1);
    CHECK(!constants_of(draw, f64) && !constants_of(draw, f32));
    CHECK(lists_bo(draw, unit0.handle) && lists_bo(draw, unit2.handle));
    /* without unit 2's texture the draw is refused, not served another unit's size */
    state.texture[2] = NULL;
    CHECK(!poulsback_fragment_draw(f, &state, &why) && why);
    poulsback_fragment_destroy(f);
    ralloc_free(shader);

    /* QUERY_ONLY: unit 1 alone, captured for its size although nothing samples it */
    shader = query_shader(QUERY_ONLY);
    CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) == SGX535_FS_OK);
    CHECK(ir.sampler_mask == 2u);
    why = NULL;
    f = poulsback_fragment_create(SGX_USE_SGX535, shader, &why);
    CHECK(f && !why && poulsback_fragment_samplers(f) == 2u);
    memset(state.texture, 0, sizeof(state.texture));
    state.texture[1] = &unit1;
    draw = poulsback_fragment_draw(f, &state, &why);
    CHECK(draw && !why && constants_of(draw, f24) == 1 && constants_of(draw, f12) == 1);
    CHECK(lists_bo(draw, unit1.handle) && draw->texture_bo_count == 1);
    poulsback_fragment_destroy(f);
    ralloc_free(shader);

    /* DYNAMIC: refused by name */
    shader = query_shader(DYNAMIC);
    CHECK(sgx535_fs_from_nir_reserved(SGX_USE_SGX535, shader, 0, &ir) != SGX535_FS_OK);
    CHECK(strstr(ir.reason, "dynamic texture size query"));
    why = NULL;
    CHECK(!poulsback_fragment_create(SGX_USE_SGX535, shader, &why) && why);
    ralloc_free(shader);
}

int main(void)
{
    glsl_type_singleton_init_or_ref();
    uniform_selects_reach();
    struct_integer_selects();
    loop_selects();
    bounded_phi_selects();
    fragment_selects();
    struct_integer_folds();
    float_folds();
    texture_size_queries();
    glsl_type_singleton_decref();
    printf("shader indices: %u checks\n", checks);
    return 0;
}

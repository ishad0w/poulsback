// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_nir.h"
#include "nir_lowering.h"
#include "sgx535_fs.h"
#include "sgx535_vertex_nir.h"
#include "pipe/p_screen.h"
#include "nir/nir_draw_helpers.h"
#include "nir/tgsi_to_nir.h"
#include "nir.h"
#include "nir_builder.h"
#include "nir_control_flow.h"
#include "util/hash_table.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* The lowerings the fragment compiler's reader takes (nir_lowering.h). */
#define LOWERED(field) .field = true,
static const nir_shader_compiler_options fragment_options = {
    .coarse_ddx = true,
    SGX535_NIR_FRAGMENT_LOWERING(LOWERED).io_options = nir_io_has_intrinsics,
    /* A colour split over two varyings has no byte form and iterates both. What the link does
     * not see still finds a slot: two back colours, a line stipple's coordinate and SGX545's two
     * for clip planes. */
    .max_fs_inputs_keep_vec4s = SGX535_FS_MAX_VARYINGS - 5u,
};
#undef LOWERED

void poulsback_nir_finalize_fragment(nir_shader *nir)
{
    if (!nir || nir->info.stage != MESA_SHADER_FRAGMENT)
        return;
    /* Structural passes only: instructions stay for the fragment compiler to refuse by name, and it
     * folds constant uniform addresses. */
    nir_lower_global_vars_to_local(nir);
    nir_lower_vars_to_ssa(nir);
    nir_remove_dead_derefs(nir);
    nir_remove_dead_variables(nir,
                              nir_var_shader_in | nir_var_shader_out | nir_var_uniform |
                                  nir_var_function_temp | nir_var_shader_temp,
                              NULL);
}

static void finalize(struct pipe_screen *screen, nir_shader *nir, bool optimize)
{
    (void)screen;
    (void)optimize;
    poulsback_nir_finalize_fragment(nir);
}

void poulsback_nir_screen_init(struct pipe_screen *screen)
{
    screen->nir_options[MESA_SHADER_VERTEX] = &sgx535_vertex_frontend_options;
    screen->nir_options[MESA_SHADER_FRAGMENT] = &fragment_options;
    screen->finalize_nir = finalize;
}
/* NOPERSPECTIVE as SMOOTH: the same for the utility shaders' rectangles, whose w is 1. */
static bool smooth_barycentric(nir_builder *b, nir_intrinsic_instr *in, void *data)
{
    (void)b;
    (void)data;
    if ((in->intrinsic != nir_intrinsic_load_barycentric_pixel &&
         in->intrinsic != nir_intrinsic_load_barycentric_centroid &&
         in->intrinsic != nir_intrinsic_load_barycentric_sample) ||
        nir_intrinsic_interp_mode(in) != INTERP_MODE_NOPERSPECTIVE)
        return false;
    nir_intrinsic_set_interp_mode(in, INTERP_MODE_SMOOTH);
    return true;
}
struct nir_shader *poulsback_nir_from_tgsi(const void *tokens, struct pipe_screen *screen)
{
    nir_shader *nir = tokens ? tgsi_to_nir(tokens, screen, false) : NULL;
    if (nir)
        nir->info.internal = true;
    if (nir && nir->info.stage == MESA_SHADER_FRAGMENT) {
        nir_lower_io_passes(nir, false);
        NIR_PASS(_, nir, nir_recompute_io_bases, nir_var_shader_in | nir_var_shader_out);
        NIR_PASS(_, nir, nir_shader_intrinsics_pass, smooth_barycentric, nir_metadata_all, NULL);
        poulsback_nir_finalize_fragment(nir);
    }
    return nir;
}

unsigned poulsback_nir_stipple_unit(const nir_shader *nir, unsigned units)
{
    uint32_t read = nir->info.textures_used[0]; /* every element of an array of samplers */
    nir_foreach_function_impl(impl, nir) nir_foreach_block(block, impl)
        nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_tex)
            continue;
        const nir_tex_instr *tex = nir_instr_as_tex(instr);
        read |= tex->sampler_index < 32 ? UINT32_C(1) << tex->sampler_index : 0;
    }
    for (unsigned unit = 0; unit < units && unit < 32; unit++)
        if (!(read >> unit & 1u))
            return unit;
    return units;
}

/* Input SLOT, one that a variant adds, at the pixel's centre. */
static nir_def *own_input(nir_builder *b, unsigned components, unsigned slot)
{
    b->shader->info.inputs_read |= BITFIELD64_BIT(slot);
    return nir_load_interpolated_input(
        b, components, 32, nir_load_barycentric_pixel(b, 32, .interp_mode = INTERP_MODE_SMOOTH),
        nir_imm_int(b, 0), .io_semantics.location = slot, .io_semantics.num_slots = 1);
}

nir_shader *poulsback_nir_stipple_fragment(const nir_shader *nir, unsigned unit, bool lines)
{
    nir_shader *s = nir_shader_clone(NULL, nir);
    if (!s)
        return NULL;
    nir_builder at = nir_builder_at(nir_before_impl(nir_shader_get_entrypoint(s))), *b = &at;
    nir_def *texel = nir_trim_vector(b, nir_load_frag_coord(b), 2);
    if (lines) {
        nir_def *line = own_input(b, 3, POULSBACK_LINE_PATTERN);
        nir_def *along =
            nir_fadd(b, nir_fdot2(b, texel, nir_trim_vector(b, line, 2)), nir_channel(b, line, 2));
        texel = nir_vec2(b, nir_fadd_imm(b, nir_ffloor(b, along), 0.5), nir_imm_float(b, 0.5f));
    }
    nir_def *clear =
        nir_tex(b, nir_fmul_imm(b, texel, 1.0 / 32.0), .dim = GLSL_SAMPLER_DIM_2D,
                .dest_type = nir_type_float32, .texture_index = unit, .sampler_index = unit);
    nir_discard_if(b, nir_fneu_imm(b, nir_channel(b, clear, 3), 0.0));
    s->info.fs.uses_discard = true;
    BITSET_SET(s->info.textures_used, unit);
    BITSET_SET(s->info.samplers_used, unit);
    poulsback_nir_finalize_fragment(s);
    return s;
}

uint16_t poulsback_nir_sprite_units(const nir_shader *nir)
{
    return (uint16_t)(POULSBACK_SMOOTH_POINT |
                      (nir->info.inputs_read >> VARYING_SLOT_TEX0 & 0xffu));
}
static bool cover_alpha(nir_builder *b, nir_intrinsic_instr *in, void *coverage)
{
    if (in->intrinsic != nir_intrinsic_store_output)
        return false;
    const unsigned at = nir_intrinsic_io_semantics(in).location,
                   alpha = 3u - nir_intrinsic_component(in);
    nir_def *value = in->src[0].ssa;
    if ((at != FRAG_RESULT_COLOR && at < FRAG_RESULT_DATA0) || alpha >= value->num_components)
        return false;
    b->cursor = nir_before_instr(&in->instr);
    nir_def *covered = nir_fmul(b, nir_channel(b, value, alpha),
                                nir_f2fN(b, (nir_def *)coverage, value->bit_size));
    nir_src_rewrite(&in->src[0], nir_vector_insert_imm(b, value, covered, alpha));
    return true;
}
/* The coordinate runs from 0 to 1 over the square's N pixels, so its derivative is 1 / N. */
static void smooth_point(nir_shader *s)
{
    nir_builder at = nir_builder_at(nir_before_impl(nir_shader_get_entrypoint(s))), *b = &at;
    nir_def *place = own_input(b, 2, VARYING_SLOT_PNTC);
    nir_def *off = nir_fadd_imm(b, place, -0.5);
    nir_def *inside = nir_fsub_imm(b, 0.5, nir_fsqrt(b, nir_fdot2(b, off, off)));
    nir_def *pixels = nir_fdiv(b, inside, nir_ddx(b, nir_channel(b, place, 0)));
    /* Not at 0: a square root a rounding step low would keep a pixel that the disc only meets. */
    nir_discard_if(b, nir_flt_imm(b, pixels, 1.0 / 512.0));
    s->info.fs.uses_discard = true;
    NIR_PASS(_, s, nir_shader_intrinsics_pass, cover_alpha, nir_metadata_control_flow,
             nir_fsat(b, pixels));
    poulsback_nir_finalize_fragment(s);
}

nir_shader *poulsback_nir_sprite_fragment(const nir_shader *nir, unsigned mask)
{
    nir_shader *s = nir_shader_clone(NULL, nir);
    if (!s)
        return NULL;
    if (mask == POULSBACK_SMOOTH_POINT) {
        smooth_point(s);
        return s;
    }
    /* The pass keeps each load as wide as the read was, but a sprite's coordinate has two
     * components: a wider slot would be iterated past them. */
    NIR_PASS(_, s, nir_lower_texcoord_replace_late, mask, false);
    NIR_PASS(_, s, nir_opt_shrink_vectors, false);
    return s;
}

static int projector_tex_index(const nir_def *def)
{
    unsigned comp = 0;
    for (unsigned hop = 0; hop < 8u && def; hop++) {
        const nir_instr *parent = nir_def_instr(def);
        if (parent->type == nir_instr_type_alu) {
            const nir_alu_instr *alu = nir_instr_as_alu(parent);
            if (alu->op == nir_op_mov) {
                comp = alu->src[0].swizzle[comp];
                def = alu->src[0].src.ssa;
                continue;
            }
            if (alu->op == nir_op_vec2 || alu->op == nir_op_vec3 || alu->op == nir_op_vec4) {
                if (comp >= nir_op_infos[alu->op].num_inputs)
                    return -1;
                const unsigned swiz = alu->src[comp].swizzle[0];
                def = alu->src[comp].src.ssa;
                comp = swiz;
                continue;
            }
            return -1;
        }
        if (parent->type != nir_instr_type_intrinsic)
            return -1;
        const nir_intrinsic_instr *in = nir_instr_as_intrinsic(parent);
        if (in->intrinsic != nir_intrinsic_load_interpolated_input &&
            in->intrinsic != nir_intrinsic_load_input)
            return -1;
        const unsigned off_idx = in->intrinsic == nir_intrinsic_load_interpolated_input ? 1u : 0u;
        if (!nir_src_is_const(in->src[off_idx]) || nir_src_as_uint(in->src[off_idx]))
            return -1;
        const unsigned loc = nir_intrinsic_io_semantics(in).location;
        const unsigned slot_comp = nir_intrinsic_component(in) + comp;
        if (slot_comp != 3u || loc < VARYING_SLOT_TEX0 || loc > VARYING_SLOT_TEX7)
            return -1;
        return (int)(loc - VARYING_SLOT_TEX0);
    }
    return -1;
}

static uint8_t walk_unit_projectors(nir_shader *nir, uint8_t drop_mask, bool drop)
{
    if (!nir || nir->info.stage != MESA_SHADER_FRAGMENT)
        return 0;
    uint8_t mask = 0;
    nir_foreach_function_impl(impl, nir) nir_foreach_block(block, impl)
        nir_foreach_instr_safe(instr, block)
    {
        if (instr->type != nir_instr_type_tex)
            continue;
        nir_tex_instr *tex = nir_instr_as_tex(instr);
        const int idx = nir_tex_instr_src_index(tex, nir_tex_src_projector);
        if (idx < 0)
            continue;
        const int slot = projector_tex_index(tex->src[idx].src.ssa);
        if (slot < 0)
            continue;
        mask |= (uint8_t)(1u << slot);
        if (drop && ((drop_mask >> slot) & 1u))
            nir_tex_instr_remove_src(tex, (unsigned)idx);
    }
    return mask;
}

uint8_t poulsback_nir_proj_tex_mask(const nir_shader *nir)
{
    return walk_unit_projectors((nir_shader *)nir, 0u, false);
}

nir_shader *poulsback_nir_drop_unit_projector_fragment(const nir_shader *nir, uint8_t mask)
{
    nir_shader *s = nir_shader_clone(NULL, nir);
    if (!s)
        return NULL;
    walk_unit_projectors(s, mask, true);
    NIR_PASS(_, s, nir_opt_dce);
    NIR_PASS(_, s, nir_opt_shrink_vectors, false);
    poulsback_nir_finalize_fragment(s);
    return s;
}
static unsigned io_slots(const struct glsl_type *type, bool bindless)
{
    (void)bindless;
    return glsl_count_attribute_slots(type, false);
}
nir_shader *poulsback_nir_split_colours(const nir_shader *nir, uint32_t shared, unsigned first)
{
    const uint64_t colour =
        VARYING_BIT_COL0 | VARYING_BIT_COL1 | VARYING_BIT_BFC0 | VARYING_BIT_BFC1;
    nir_shader *s = nir_shader_clone(NULL, nir);
    struct hash_table *copies = s ? _mesa_pointer_hash_table_create(s) : NULL;
    if (!copies) {
        ralloc_free(s);
        return NULL;
    }
    nir_function_impl *impl = nir_shader_get_entrypoint(s);
    NIR_PASS(_, s, nir_lower_returns);
    NIR_PASS(_, s, nir_lower_var_copies);
    NIR_PASS(_, s, nir_lower_io, nir_var_shader_in, io_slots, (nir_lower_io_options)0);
    /* The outputs become temporaries, which copies past END store once. */
    nir_builder b = nir_builder_at(nir_after_impl(impl));
    nir_nop(&b);
    nir_instr *end = nir_block_last_instr(nir_impl_last_block(impl));
    NIR_PASS(_, s, nir_lower_io_vars_to_temporaries, impl, nir_var_shader_out);
    NIR_PASS(_, s, nir_lower_global_vars_to_local);
    /* the body before END twice, the second one on variables of its own */
    struct exec_list locals;
    exec_list_make_empty(&locals);
    nir_foreach_function_temp_variable(v, impl)
    {
        nir_variable *copy = nir_variable_clone(v, s);
        exec_list_push_tail(&locals, &copy->node);
        _mesa_hash_table_insert(copies, v, copy);
    }
    exec_list_append(&impl->locals, &locals);
    nir_cf_list body, second;
    nir_cf_extract(&body, nir_before_impl(impl), nir_before_instr(end));
    nir_cf_list_clone(&second, &body, &impl->cf_node, copies);
    foreach_list_typed(nir_cf_node, node, node, &second.list)
        nir_foreach_block_in_cf_node(block, node) nir_foreach_instr(instr, block)
    {
        if (instr->type != nir_instr_type_intrinsic)
            continue;
        nir_intrinsic_instr *x = nir_instr_as_intrinsic(instr);
        const unsigned input =
            x->intrinsic == nir_intrinsic_load_input ? (unsigned)nir_intrinsic_base(x) : 32u;
        if (input < 32u && (shared >> input & 1u))
            nir_intrinsic_set_base(
                x, (int)(first + util_bitcount(shared & ((UINT32_C(1) << input) - 1u))));
    }
    nir_cf_reinsert(&second, nir_before_impl(impl));
    nir_cf_reinsert(&body, nir_before_impl(impl));
    nir_instr_remove(end);
    /* the colours are stored from the second one's */
    nir_foreach_instr(instr, nir_impl_last_block(impl))
    {
        if (instr->type != nir_instr_type_intrinsic ||
            nir_instr_as_intrinsic(instr)->intrinsic != nir_intrinsic_copy_deref)
            continue;
        const nir_intrinsic_instr *x = nir_instr_as_intrinsic(instr);
        const int location = nir_src_as_deref(x->src[0])->var->data.location;
        nir_deref_instr *from = nir_src_as_deref(x->src[1]);
        if (location < 64 && (colour >> location & 1u))
            from->var = _mesa_hash_table_search(copies, from->var)->data;
    }
    nir_validate_shader(s, "after poulsback_nir_split_colours");
    return s;
}
bool poulsback_link_limit(const char *refusal)
{
    /* Reasons as fs_nir.c, vertex_nir_adapter.c and poulsback_vertex.c spell them; every other
     * reason is a construct. */
    static const char *const limits[] = {
        "instructions",           /* either stage's instruction count */
        "phis",                   /* the fragment stage's registers for values across flow */
        "registers",              /* the vertex stage's temporaries */
        "constant registers",     /* the vertex stage's SA words */
        "attributes on this GPU", /* the vertex stage's PA words, fewer on the SGX545 */
        "uniform words",          /* the fragment stage's constant buffer */
        "more than 10 varyings",  /* the fragment stage's inputs */
        "more than 16 outputs",   /* the vertex stage's */
        "memory",
        "its instructions or temporaries do not fit one link", /* the vertex link trial */
    };
    for (unsigned k = 0; refusal && k < sizeof(limits) / sizeof(limits[0]); k++)
        if (!strcmp(refusal, limits[k]))
            return true;
    return false;
}

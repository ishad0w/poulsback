// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_nir.h"
#include "nir_lowering.h"
#include "sgx535_vertex.h"
#include "pipe/p_screen.h"
#include "nir/nir_draw_helpers.h"
#include "nir/nir_to_tgsi.h"
#include "nir/tgsi_to_nir.h"
#include "nir.h"
#include "nir_builder.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* The lowerings the fragment compiler's reader takes (nir_lowering.h). */
#define LOWERED(field) .field = true,
static const nir_shader_compiler_options fragment_options = {
    SGX535_NIR_FRAGMENT_LOWERING(LOWERED).io_options = nir_io_has_intrinsics,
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

/* Unrolling is budgeted for four scalar lanes: Mesa's cost limit is 26 times max_unroll_iterations.
 * Written once per process, as contexts compile through it while another screen is made. */
static nir_shader_compiler_options vertex_options;
static pthread_once_t vertex_options_once = PTHREAD_ONCE_INIT;

static void finalize(struct pipe_screen *screen, nir_shader *nir, bool optimize)
{
    (void)screen;
    (void)optimize;
    poulsback_nir_finalize_fragment(nir);
}

static void vertex_options_init(void)
{
    vertex_options = nir_to_tgsi_compiler_options;
    /* apart from the program's size cap: raising the cap changes no loop's code */
    vertex_options.max_unroll_iterations = 3u;
    vertex_options.lower_bitops = true;
}

void poulsback_nir_screen_init(struct pipe_screen *screen)
{
    pthread_once(&vertex_options_once, vertex_options_init);
    screen->nir_options[MESA_SHADER_VERTEX] = &vertex_options;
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
    uint32_t read = 0;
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

nir_shader *poulsback_nir_stipple_fragment(const nir_shader *nir, unsigned unit)
{
    nir_shader *s = nir_shader_clone(NULL, nir);
    unsigned pass_unit;
    if (!s)
        return NULL;
    /* nir_lower_pstipple_fs ignores its fixed-unit argument and takes the unit past the sampler
     * variables, which st's finalized NIR no longer holds. Its read, the first in the entry block,
     * is moved to UNIT. */
    NIR_PASS(_, s, nir_lower_pstipple_fs, &pass_unit, unit, true, false, nir_type_bool1);
    nir_foreach_instr(instr, nir_start_block(nir_shader_get_entrypoint(s)))
    {
        if (instr->type == nir_instr_type_tex) {
            nir_tex_instr *tex = nir_instr_as_tex(instr);
            tex->texture_index = tex->sampler_index = unit;
            break;
        }
    }
    BITSET_SET(s->info.textures_used, unit);
    BITSET_SET(s->info.samplers_used, unit);
    poulsback_nir_finalize_fragment(s);
    return s;
}

nir_shader *poulsback_nir_sprite_fragment(const nir_shader *nir, unsigned mask)
{
    nir_shader *s = nir_shader_clone(NULL, nir);
    if (!s)
        return NULL;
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
bool poulsback_link_limit(const char *refusal)
{
    /* Reasons as fs_nir.c, vertex_nir_adapter.c and poulsback_vertex.c spell them; every other
     * reason is a construct. */
    static const char *const limits[] = {
        "instructions",              /* either stage's instruction count */
        "phis",                      /* the fragment stage's registers for values across flow */
        "registers",                 /* the vertex stage's temporaries */
        "constant registers",        /* the vertex stage's SA words */
        "uniform dword beyond 4095", /* the fragment stage's constant buffer */
        "more than 10 varyings",     /* the fragment stage's inputs */
        "more than 16 outputs",      /* the vertex stage's */
        "memory",
        "its instructions or temporaries do not fit one link", /* the vertex link trial */
    };
    for (unsigned k = 0; refusal && k < sizeof(limits) / sizeof(limits[0]); k++)
        if (!strcmp(refusal, limits[k]))
            return true;
    return false;
}

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef NIR_TAINT_H
#define NIR_TAINT_H

#include "nir.h"
#include "util/bitset.h"
#include <stdlib.h>

/* Whether an if's condition is computed from a load SEED marks or a texture read TEX_SEED marks
 * (either may be NULL). Such a condition must be refused, or its fetches run in the invalid pixels
 * too (FETCH_INVALID in fs_nir.c), or every instance branch for itself (each_instance in
 * vertex_nir_adapter.c): fetches and texture reads skip the invalid pixels or instances, whose
 * stale values a task-uniform branch may take, though NIR's divergence analysis calls a read at
 * uniform coordinates uniform. True without memory. */
static inline bool sgx535_nir_condition_reads_from(
    nir_function_impl *impl, bool (*seed)(const void *, const nir_intrinsic_instr *),
    bool (*tex_seed)(const void *, const nir_tex_instr *), const void *data)
{
    BITSET_WORD *read = BITSET_CALLOC(impl->ssa_alloc);
    bool progress = true, found = false;
    if (!read)
        return true;
    while (progress) {
        progress = false;
        nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
        {
            nir_def *def = nir_instr_def(instr);
            bool marked = false;
            if (!def || BITSET_TEST(read, def->index))
                continue;
            if (instr->type == nir_instr_type_intrinsic) {
                marked = seed && seed(data, nir_instr_as_intrinsic(instr));
            } else if (instr->type == nir_instr_type_tex) {
                marked = tex_seed && tex_seed(data, nir_instr_as_tex(instr));
            } else if (instr->type == nir_instr_type_alu) {
                const nir_alu_instr *x = nir_instr_as_alu(instr);
                for (unsigned i = 0; i < nir_op_infos[x->op].num_inputs; i++)
                    marked |= BITSET_TEST(read, x->src[i].src.ssa->index);
            } else if (instr->type == nir_instr_type_phi) {
                nir_foreach_phi_src(src, nir_instr_as_phi(instr)) marked |=
                    BITSET_TEST(read, src->src.ssa->index);
            }
            if (marked) {
                BITSET_SET(read, def->index);
                progress = true;
            }
        }
    }
    nir_foreach_block(block, impl)
    {
        nir_if *nif = nir_block_get_following_if(block);
        found |= nif && BITSET_TEST(read, nif->condition.ssa->index);
    }
    free(read);
    return found;
}

static inline bool sgx535_nir_condition_reads(nir_function_impl *impl,
                                              bool (*seed)(const void *,
                                                           const nir_intrinsic_instr *),
                                              const void *data)
{
    return sgx535_nir_condition_reads_from(impl, seed, NULL, data);
}

static inline bool sgx535_nir_reach(BITSET_WORD *set, const nir_src *src)
{
    const bool fresh = !BITSET_TEST(set, src->ssa->index);
    BITSET_SET(set, src->ssa->index);
    return fresh;
}

/* The converse: the definitions a branch condition is computed from through ALU operations and
 * phis, by index. NULL without memory. */
static inline BITSET_WORD *sgx535_nir_condition_reach(nir_function_impl *impl)
{
    BITSET_WORD *reach = BITSET_CALLOC(impl->ssa_alloc);
    bool progress = true;
    if (!reach)
        return NULL;
    nir_foreach_block(block, impl)
    {
        nir_if *nif = nir_block_get_following_if(block);
        if (nif)
            BITSET_SET(reach, nif->condition.ssa->index);
    }
    while (progress) {
        progress = false;
        nir_foreach_block_reverse(block, impl) nir_foreach_instr_reverse(instr, block)
        {
            const nir_def *def = nir_instr_def(instr);
            if (!def || !BITSET_TEST(reach, def->index))
                continue;
            if (instr->type == nir_instr_type_alu)
                for (unsigned i = 0; i < nir_op_infos[nir_instr_as_alu(instr)->op].num_inputs; i++)
                    progress |= sgx535_nir_reach(reach, &nir_instr_as_alu(instr)->src[i].src);
            else if (instr->type == nir_instr_type_phi)
                nir_foreach_phi_src(src, nir_instr_as_phi(instr)) progress |=
                    sgx535_nir_reach(reach, &src->src);
        }
    }
    return reach;
}

/* MARK sees every intrinsic of that set. Without memory it sees none, so a caller that must not
 * miss one also checks with sgx535_nir_condition_reads. */
static inline void sgx535_nir_condition_sources(nir_function_impl *impl,
                                                void (*mark)(void *, const nir_intrinsic_instr *),
                                                void *data)
{
    BITSET_WORD *reach = sgx535_nir_condition_reach(impl);
    if (!reach)
        return;
    nir_foreach_block(block, impl) nir_foreach_instr(instr, block)
    {
        const nir_def *def = nir_instr_def(instr);
        if (def && instr->type == nir_instr_type_intrinsic && BITSET_TEST(reach, def->index))
            mark(data, nir_instr_as_intrinsic(instr));
    }
    free(reach);
}

#endif

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef NIR_LOOP_EXITS_H
#define NIR_LOOP_EXITS_H

#include "nir.h"

/* The values behind a loop that the draw's cap may end at any round's top
 * (docs/internals/compiler/index.md#counting-rounds). */
static inline bool block_inside_loop(nir_block *block, nir_loop *loop)
{
    for (nir_cf_node *node = &block->cf_node; node; node = node->parent)
        if (node == &loop->cf_node)
            return true;
    return false;
}
static inline bool inside_loop(nir_def *value, nir_loop *loop)
{
    return block_inside_loop(nir_def_instr(value)->block, loop);
}

/* The value V of LOOP as its top finds it: V itself from before the loop or handed on by the
 * rounds, or the phi that hands V on, which holds V of the round before and, in the first, the
 * value the loop was entered with. NULL when nothing hands V on. */
static inline nir_def *at_loop_top(nir_def *v, nir_loop *loop)
{
    if (!inside_loop(v, loop))
        return v;
    nir_foreach_phi(phi, nir_loop_first_block(loop)) if (&phi->def == v) return v;
    nir_foreach_phi(phi, nir_loop_first_block(loop))
        nir_foreach_phi_src(src, phi) if (src->src.ssa == v) return &phi->def;
    return NULL;
}

#endif

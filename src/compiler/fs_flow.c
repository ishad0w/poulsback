// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What may run with per-pixel flow (MODE1; docs/internals/compiler/fragment.md#ir). Each pixel runs
 * as its own thread with its own PC, so structured flow needs no reconvergence while the program
 * has no quad effects and no sync (EMGD's nested and mixed-exit programs run so). A TEST and what
 * it predicates stay together, so p0 does not live across a branch or a loop's end; a discard's
 * verdict in p1 does, for each pixel its own. */
#include "sgx535_fs.h"
#include <stdbool.h>

/* A 2D read at an explicit LOD, or at level 0 for the units in LEVEL0, takes no other pixel's
 * coordinate. Its sampler's form is texture()'s matter in fs_emit.c. */
static bool level_read(const struct sgx535_fs_instruction *ir,
                       const struct sgx535_fs_instruction *in, uint32_t level0)
{
    if (in->op == SGX535_FS_TEXC)
        in = &ir[in->src[0]];
    return in->op == SGX535_FS_TEX && in->dim == 2 && !in->imm &&
           (in->comp == SGX535_FS_TEX_LOD ||
            (in->comp == SGX535_FS_TEX_IMPLICIT && level0 >> in->index & 1u));
}

/* A read of the draw's copy: its address is the index held under the mask, so a pixel without a
 * sample stays inside the copy too. */
static bool memory_read(const struct sgx535_fs_instruction *in)
{
    return in->op == SGX535_FS_FETCH || in->op == SGX535_FS_FETCHC;
}

static enum sgx535_fs_status fail(struct sgx535_fs_program *out, uint32_t at, const char *reason)
{
    out->failed_at = at;
    out->reason = reason;
    return SGX535_FS_ERR_UNSUPPORTED;
}

enum sgx535_fs_status sgx535_fs_varying_flow(const struct sgx535_fs_instruction *ir, uint32_t count,
                                             uint32_t level0, struct sgx535_fs_program *out)
{
    uint32_t last_end = 0, depth = 0, loops = 0; /* open loops */
    uint32_t loop_at[SGX535_FS_MAX_DEPTH];       /* open scopes: is a loop */
    bool marked = false, marked_loop = false, left = false, verdict = false, fetches = false;
    for (uint32_t i = 0; i < count; i++) {
        marked |= (ir[i].op == SGX535_FS_LOOP || ir[i].op == SGX535_FS_IF) && ir[i].imm;
        marked_loop |= ir[i].op == SGX535_FS_LOOP && ir[i].imm;
        if (ir[i].op == SGX535_FS_ENDLOOP)
            last_end = i;
    }
    if (!marked)
        return SGX535_FS_OK;
    if (!marked_loop)
        return fail(out, 0, "varying guard without loop");
    for (uint32_t i = 0; i < count; i++) {
        const struct sgx535_fs_instruction *in = &ir[i];
        if ((in->op >= SGX535_FS_TEXSIZE && !memory_read(in)) ||
            (in->op >= SGX535_FS_DDX && in->op <= SGX535_FS_DDY) ||
            (in->op >= SGX535_FS_TEX && in->op <= SGX535_FS_TEXC && !level_read(ir, in, level0)))
            return fail(out, i, "varying loop effect or flow");
        switch (in->op) {
        case SGX535_FS_LOOP:
        case SGX535_FS_IF:
            if (in->op == SGX535_FS_IF && !loops) {
                if (!in->imm || out->outer_guard || depth || left)
                    return fail(out, i, "varying loop guard");
                out->outer_guard = 1;
            }
            if (depth == SGX535_FS_MAX_DEPTH)
                return fail(out, i, "nesting");
            loop_at[depth++] = in->op == SGX535_FS_LOOP;
            loops += in->op == SGX535_FS_LOOP;
            break;
        case SGX535_FS_ENDIF:
        case SGX535_FS_ENDLOOP:
            loops -= loop_at[--depth];
            left |= !loops;
            break;
        case SGX535_FS_KILL:
            verdict = true;
            break;
        case SGX535_FS_FETCH:
            fetches = true;
            break;
        case SGX535_FS_OUTPUT:
            if (i < last_end || depth)
                return fail(out, i, "varying loop output");
            verdict |= in->index == SGX535_FS_DEPTH;
            break;
        default:
            break;
        }
    }
    /* not measured: a second phase behind a guard (sgx535_fs_link refuses the other ones) */
    if (out->outer_guard && verdict)
        return fail(out, 0, "varying loop guard beside a discard or a written depth");
    if (out->outer_guard && fetches)
        return fail(out, 0, "varying loop guard beside a memory fetch");
    out->per_instance = 1;
    return SGX535_FS_OK;
}

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What the partial-render programs of both cores share. */
#ifndef SGX535_SPM_INTERNAL_H
#define SGX535_SPM_INTERNAL_H
#include "sgx535_spm.h"

static inline void spm_add(struct sgx535_spm_program *p, uint32_t kind, uint32_t offset,
                           uint32_t value)
{
    p->actions[p->count++] = (struct sgx535_engine121_action){kind, offset, value, 0};
}

/* The DPM_ID of a handoff from CONTEXT, which DPM_ID must name for the TA. */
static inline enum sgx535_engine121_status spm_handoff_id(uint32_t dpm_id, uint32_t context,
                                                          uint32_t state_table, uint32_t *id)
{
    if (context > 1u || !state_table)
        return SGX535_ENGINE121_INVALID;
    if (state_table & 15u)
        return SGX535_ENGINE121_ALIGNMENT;
    if ((dpm_id >> 2 & 1u) != context || (dpm_id & 1u) != context)
        return SGX535_ENGINE121_STALE;
    *id = SGX535_SPM_HANDOFF_DPM_ID(dpm_id, context);
    return SGX535_ENGINE121_OK;
}
#endif

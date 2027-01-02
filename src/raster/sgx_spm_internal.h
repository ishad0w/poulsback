// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What the partial-render programs of both cores share. */
#ifndef SGX_SPM_INTERNAL_H
#define SGX_SPM_INTERNAL_H
#include "sgx_spm.h"

static inline void spm_add(struct sgx_spm_program *p, uint32_t kind, uint32_t offset,
                           uint32_t value)
{
    p->actions[p->count++] = (struct sgx_engine_action){kind, offset, value, 0};
}

/* The DPM_ID of a handoff from CONTEXT, which DPM_ID must name for the TA. */
static inline enum sgx_engine_status spm_handoff_id(uint32_t dpm_id, uint32_t context,
                                                    uint32_t state_table, uint32_t *id)
{
    if (context > 1u || !state_table)
        return SGX_ENGINE_INVALID;
    if (state_table & 15u)
        return SGX_ENGINE_ALIGNMENT;
    if ((dpm_id >> 2 & 1u) != context || (dpm_id & 1u) != context)
        return SGX_ENGINE_STALE;
    *id = SGX_SPM_HANDOFF_DPM_ID(dpm_id, context);
    return SGX_ENGINE_OK;
}
#endif

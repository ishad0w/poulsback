// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What the register programs of the cores share. */
#ifndef SGX_ENGINE_INTERNAL_H
#define SGX_ENGINE_INTERNAL_H
#include "sgx_engine.h"

static inline void write_action(struct sgx_engine_action *a, size_t *n, uint32_t reg,
                                uint32_t value)
{
    a[(*n)++] = (struct sgx_engine_action){SGX_ENGINE_WRITE, reg, value, 0};
}

/* Every bit of MASK, acknowledged, then gone. */
static inline void event_barrier(struct sgx_engine_action *a, size_t *n, uint32_t status,
                                 uint32_t ack, uint32_t mask)
{
    a[(*n)++] = (struct sgx_engine_action){SGX_ENGINE_WAIT_SET, status, mask, mask};
    write_action(a, n, ack, mask);
    a[(*n)++] = (struct sgx_engine_action){SGX_ENGINE_WAIT_CLEAR, status, 0, mask};
}

/* The scene of BINDING's render and the one of its storage's layout, both by BUILD, the core's
 * function for it. Two jobs of different sizes may be in flight in one storage, a TA beside the
 * other's raster: arrays placed by each render's size would overlap. */
enum sgx_engine_status sgx_engine_bound_scene(sgx_engine_scene_builder *build,
                                              const struct sgx_engine_scene_binding *binding,
                                              struct sgx_engine_scene *scene,
                                              struct sgx_engine_scene *layout);
/* The byte offset of region-header array ARRAY. */
uint32_t sgx_engine_region_offset(const struct sgx_engine_scene *layout, uint32_t array);

#endif

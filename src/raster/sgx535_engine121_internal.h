// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What the register programs of the cores share. */
#ifndef SGX535_ENGINE121_INTERNAL_H
#define SGX535_ENGINE121_INTERNAL_H
#include "sgx535_engine121.h"

static inline void write_action(struct sgx535_engine121_action *a, size_t *n, uint32_t reg,
                                uint32_t value)
{
    a[(*n)++] = (struct sgx535_engine121_action){SGX535_ENGINE121_WRITE, reg, value, 0};
}

/* Every bit of MASK, acknowledged, then gone. */
static inline void event_barrier(struct sgx535_engine121_action *a, size_t *n, uint32_t status,
                                 uint32_t ack, uint32_t mask)
{
    a[(*n)++] = (struct sgx535_engine121_action){SGX535_ENGINE121_WAIT_SET, status, mask, mask};
    write_action(a, n, ack, mask);
    a[(*n)++] = (struct sgx535_engine121_action){SGX535_ENGINE121_WAIT_CLEAR, status, 0, mask};
}

/* The scene of BINDING's render and the one of its storage's layout, both by BUILD, the core's
 * function for it. Two jobs of different sizes may be in flight in one storage, a TA beside the
 * other's raster: arrays placed by each render's size would overlap. */
enum sgx535_engine121_status sgx535_engine121_bound_scene(
    sgx535_engine121_scene_builder *build, const struct sgx535_engine121_scene_binding *binding,
    struct sgx535_engine121_scene *scene, struct sgx535_engine121_scene *layout);
/* The byte offset of region-header array ARRAY. */
uint32_t sgx535_engine121_region_offset(const struct sgx535_engine121_scene *layout,
                                        uint32_t array);

#endif

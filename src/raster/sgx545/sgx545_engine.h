// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The SGX545's register programs of a scene. The types and the rules are those of
 * sgx_engine.h; the free lists' program is the one there with load_waits. */
#ifndef SGX545_ENGINE_H
#define SGX545_ENGINE_H
#include "sgx_engine.h"

#define SGX545_ENGINE_START_UP_ACTIONS 40u
#define SGX545_ENGINE_TA_ACTIONS 35u
#define SGX545_ENGINE_RASTER_ACTIONS 19u /* at most */

extern const struct sgx_engine_action sgx545_engine_start_up[SGX545_ENGINE_START_UP_ACTIONS];

/* One sample. sgx_engine_scene_bytes gives the bytes. */
sgx_engine_scene_builder sgx545_engine_scene_build;
enum sgx_engine_status sgx545_engine_ta_build(const struct sgx_engine_scene_binding *scene,
                                              struct sgx_engine_action *out, size_t capacity,
                                              size_t *written);
/* No TA runs beside this core's raster: beside_ta is clear. */
size_t sgx545_engine_raster_build(const struct sgx_engine_raster *raster,
                                  struct sgx_engine_action *out);

#endif

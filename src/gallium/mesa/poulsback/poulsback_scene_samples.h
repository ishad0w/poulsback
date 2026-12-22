// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_SCENE_SAMPLES_H
#define POULSBACK_SCENE_SAMPLES_H
#include "sgx535_single_sample.h"

struct nir_shader;

#define POULSBACK_SCENE_SAMPLE_INPUT_VERSION 1u

/* Taken from the bindings the draw uses, at the draw. A record without its version is missing, not
 * a default. The counts are what the application bound, not what the hardware takes. */
struct poulsback_scene_sample_input {
    uint32_t version, framebuffer_samples, effective_framebuffer_samples;
    uint32_t min_samples, sample_mask;
    uint32_t color_resource_samples, color_storage_samples, color_surface_samples;
    uint32_t depth_resource_samples, depth_storage_samples, depth_surface_samples;
    uint32_t multisample, force_persample_interp, no_ms_sample_mask_out;
};
/* The sample source of INPUT's bindings and the shader's sample use (NULL: a template without
 * any). */
int poulsback_scene_sample_source(const struct poulsback_scene_sample_input *,
                                  const struct nir_shader *, struct sgx535_single_sample_source *);
#endif

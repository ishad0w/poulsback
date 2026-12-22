// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_SAMPLER_H
#define POULSBACK_SAMPLER_H
#include "compiler/shader_enums.h"
#include "pipe/p_state.h"
struct pipe_context;
struct pipe_sampler_state;
struct pipe_sampler_view;
struct pipe_resource;
struct poulsback_sampler_bank;

/* Whether storage of one format may be viewed as the other: linear and sRGB twins share bytes and
 * channels, and a BGRX8 view ignores BGRA8's alpha. The reverse is refused, as X storage has no
 * alpha to give. */
static inline bool poulsback_sampler_view_compatible(enum pipe_format storage,
                                                     enum pipe_format view)
{
    if (storage == view)
        return true;
    if ((storage == PIPE_FORMAT_B8G8R8A8_UNORM || storage == PIPE_FORMAT_B8G8R8A8_SRGB) &&
        (view == PIPE_FORMAT_B8G8R8X8_UNORM || view == PIPE_FORMAT_B8G8R8X8_SRGB))
        return true;
    switch (storage) {
#define TWIN(linear, srgb)                                                                         \
    case PIPE_FORMAT_##linear:                                                                     \
        return view == PIPE_FORMAT_##srgb;                                                         \
    case PIPE_FORMAT_##srgb:                                                                       \
        return view == PIPE_FORMAT_##linear
        TWIN(B8G8R8A8_UNORM, B8G8R8A8_SRGB);
        TWIN(B8G8R8X8_UNORM, B8G8R8X8_SRGB);
        TWIN(DXT1_RGB, DXT1_SRGB);
        TWIN(DXT1_RGBA, DXT1_SRGBA);
        TWIN(DXT3_RGBA, DXT3_SRGBA);
        TWIN(DXT5_RGBA, DXT5_SRGBA);
#undef TWIN
    default:
        return false;
    }
}

/* A context's sampler states, views and their bindings. A deleted state lives while it is bound; a
 * view keeps its resource until its last reference goes, which another context of the screen may
 * drop. close refuses new work and gives -EBUSY while a view is referenced from outside the bank;
 * destroy needs a close first. */
int poulsback_sampler_bank_create(struct pipe_context *, struct poulsback_sampler_bank **);
int poulsback_sampler_bank_close(struct poulsback_sampler_bank *);
int poulsback_sampler_bank_destroy(struct poulsback_sampler_bank *);
int poulsback_sampler_state_create(struct poulsback_sampler_bank *,
                                   const struct pipe_sampler_state *, void **);
int poulsback_sampler_state_delete(struct poulsback_sampler_bank *, void *);
/* Whether the bind would succeed and change nothing, so that a context can answer it before it ends
 * its open draw. */
bool poulsback_sampler_states_unchanged(const struct poulsback_sampler_bank *, mesa_shader_stage,
                                        unsigned start, unsigned count, void **);
bool poulsback_sampler_views_unchanged(const struct poulsback_sampler_bank *, mesa_shader_stage,
                                       unsigned start, unsigned count, unsigned trailing,
                                       struct pipe_sampler_view **);
int poulsback_sampler_states_bind(struct poulsback_sampler_bank *, mesa_shader_stage,
                                  unsigned start, unsigned count, void **);
/* A unit's bound state and view, copied. poulsback_sampler_binding references the resource for the
 * caller; _peek does not. FORMAT is PIPE_FORMAT_NONE for a view no draw takes. */
struct poulsback_sampler_binding {
    struct pipe_sampler_state sampler;
    uint32_t texture_slot, sampler_slot, target, format;
    uint32_t swizzle[4], first_level, last_level, first_layer, last_layer;
    struct pipe_resource *resource;
};
int poulsback_sampler_view_create(struct poulsback_sampler_bank *, struct pipe_resource *,
                                  const struct pipe_sampler_view *, struct pipe_sampler_view **);
int poulsback_sampler_views_bind(struct poulsback_sampler_bank *, mesa_shader_stage, unsigned start,
                                 unsigned count, unsigned trailing, struct pipe_sampler_view **);
/* The current context may not be the creator, so the view names its own bank; only a view without
 * references is destroyed. */
int poulsback_sampler_view_destroy(struct pipe_context *, struct pipe_sampler_view *);
/* The fragment stage's handles, for util_blitter to save, up to the last unit with a state or a
 * view; returns their number. */
unsigned poulsback_sampler_fragment_bound(struct poulsback_sampler_bank *,
                                          void *states[PIPE_MAX_SAMPLERS],
                                          struct pipe_sampler_view *views[PIPE_MAX_SAMPLERS]);
bool poulsback_sampler_bank_samples(const struct poulsback_sampler_bank *,
                                    const struct pipe_resource *r);
/* The number of binds that changed a slot. While it is the same, so is every binding. */
uint32_t poulsback_sampler_bank_binds(const struct poulsback_sampler_bank *);
/* -ENOENT: no state or no view is bound to UNIT. */
int poulsback_sampler_binding(struct poulsback_sampler_bank *, mesa_shader_stage stage,
                              unsigned unit, struct poulsback_sampler_binding *out);
int poulsback_sampler_binding_peek(struct poulsback_sampler_bank *, mesa_shader_stage stage,
                                   unsigned unit, struct poulsback_sampler_binding *out);
#endif

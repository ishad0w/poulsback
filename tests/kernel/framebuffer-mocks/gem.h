// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The `framebuffer` host suite's stand-in for gma500's gem.h: an object with its
 * GTT offset and stolen flag; pin and unpin count in_gart, and pin_error refuses
 * the next pin. */
#ifndef FRAMEBUFFER_MOCK_GEM_H
#define FRAMEBUFFER_MOCK_GEM_H
#include "framebuffer_kernel_mocks.h"
struct psb_gem_object {
    struct drm_gem_object base;
    u32 offset;
    bool stolen;
    int in_gart, pin_error;
};
static inline struct psb_gem_object *to_psb_gem_object(struct drm_gem_object *obj)
{
    return container_of(obj, struct psb_gem_object, base);
}
static inline int psb_gem_pin(struct psb_gem_object *pobj)
{
    int ret = pobj->pin_error;
    pobj->pin_error = 0;
    if (!ret)
        pobj->in_gart++;
    return ret;
}
static inline void psb_gem_unpin(struct psb_gem_object *pobj)
{
    pobj->in_gart--;
}
#endif

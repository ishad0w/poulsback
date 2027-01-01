// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#ifndef POULSBACK_TEST_DRAW_GPU_H
#define POULSBACK_TEST_DRAW_GPU_H

#include "poulsback_context_private.h"

int __real_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *,
                                        const struct poulsback_frame_shape *,
                                        const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *,
                                        const struct poulsback_frame_shape *,
                                        const struct poulsback_frame_gpu_draw *);

/* A twiddled target loads its old colour with a quad before the application draw. */
static bool is_load_quad(const struct poulsback_context *driver,
                         const struct poulsback_frame_gpu_draw *g)
{
    if (!driver || g->program != &driver->load_program)
        return false;
    CHECK(g->count == 6 && g->element_count == 2 && g->fragment && g->fragment->texture_bo_count);
    return true;
}

#endif

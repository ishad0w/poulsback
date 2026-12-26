// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* GALLIUM_HUD on a context of the published screen over the capability table's kernel
 * (test_captable_kernel.c): Mesa makes the overlay with its font and shaders, and the driver takes
 * them, in a build with assertions too (patches/hud-no-uniforms.patch).
 *
 * usage: poulsback-hud */
#include "poulsback_context_private.h"
#include "poulsback_public.h"
#include "test_captable.h"
#include "compiler/glsl_types.h"
#include "cso_cache/cso_context.h"
#include "hud/hud_context.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

int main(void)
{
    CHECK(!setenv("MESA_SHADER_CACHE_DISABLE", "true", 1) && !setenv("GALLIUM_HUD", "fps", 1));
    glsl_type_singleton_init_or_ref();
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    struct pipe_context *p = screen ? screen->context_create(screen, NULL, 0) : NULL;
    struct cso_context *cso = p ? cso_create_context(p, 0) : NULL;
    CHECK(cso);
    struct hud_context *hud = hud_create(cso, NULL, NULL, NULL);
    CHECK(hud && !((const struct poulsback_context *)p)->error);
    hud_destroy(hud, cso);
    cso_destroy_context(cso);
    p->destroy(p);
    screen->destroy(screen);
    printf("poulsback-hud: PASS\n");
    return 0;
}

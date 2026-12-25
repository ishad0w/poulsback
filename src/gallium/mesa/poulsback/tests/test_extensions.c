// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The screen's driconf overrides (poulsback_extensions.c): the hidden GL names
 * lead mesa_extension_override, +GLX_ARB_create_context_robustness (the robust
 * contexts device_reset_status_query backs, asserted by poulsback-loader-refusal)
 * and the hidden GLX names lead glx_extension_override, and a user's value
 * follows each, so a user's -GLX_ARB_create_context_robustness still wins (Mesa
 * applies disables last). GL_EXT_EGL_image_storage (mpv's VA-API interop on desktop
 * GL) and its _compression name stay visible. A NULL config is left alone. No GPU or loader: the option
 * cache is the loader's, built from the same descriptions (no environment
 * overrides set: Mesa caches what it reads).
 *
 * usage: poulsback-extensions */
#include "poulsback_extensions.h"
#include "pipe/p_screen.h"
#include "util/driconf.h"
#include "util/xmlconfig.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ours, in order: the robust contexts listed, the names without a path or test hidden */
#define GLX_OURS                                                                                   \
    "+GLX_ARB_create_context_robustness -GLX_ARB_fbconfig_float -GLX_EXT_fbconfig_packed_float "   \
    "-GLX_ARB_framebuffer_sRGB -GLX_EXT_framebuffer_sRGB -GLX_EXT_create_context_es_profile "      \
    "-GLX_MESA_gl_interop"

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

static const driOptionDescription descriptions[] = {
    DRI_CONF_SECTION_MISCELLANEOUS DRI_CONF_MESA_EXTENSION_OVERRIDE()
        DRI_CONF_GLX_EXTENSION_OVERRIDE() DRI_CONF_SECTION_END};

/* One loader-like configure. With user values, the cache is parsed first (as
 * a loader that already read the driconf files) and given those values, so the
 * driver's own parse is skipped and its prefix goes ahead of them. */
static void configure(driOptionCache *info, driOptionCache *cache, const char *user_gl,
                      const char *user_glx, const char **gl, const char **glx)
{
    struct pipe_screen_config config = {.options = cache, .options_info = info};
    memset(cache, 0, sizeof(*cache));
    if (user_gl || user_glx) {
        driParseConfigFiles(cache, info, &(driConfigFileParseParams){.driverName = "poulsback"});
        for (unsigned i = 0; i < 1u << cache->tableSize; i++) {
            const char *name = cache->info[i].name, *user = NULL;
            if (name && !strcmp(name, "mesa_extension_override"))
                user = user_gl;
            if (name && !strcmp(name, "glx_extension_override"))
                user = user_glx;
            if (user) {
                free(cache->values[i]._string);
                cache->values[i]._string = strdup(user);
            }
        }
    }
    CHECK(poulsback_extensions_configure(&config) == 0);
    *gl = driQueryOptionstr(cache, "mesa_extension_override");
    *glx = driQueryOptionstr(cache, "glx_extension_override");
}

int main(void)
{
    driOptionCache info, cache;
    const char *gl, *glx;
    driParseOptionInfo(&info, descriptions, sizeof(descriptions) / sizeof(descriptions[0]));
    CHECK(poulsback_extensions_configure(NULL) == 0);

    configure(&info, &cache, NULL, NULL, &gl, &glx);
    CHECK(!strcmp(glx, GLX_OURS));
    CHECK(!strncmp(gl, "-GL_ARB_draw_elements_base_vertex ", 34));
    CHECK(!strstr(gl, "GLX_"));
    CHECK(!strstr(gl, "GL_EXT_EGL_image_storage"));
    CHECK(!strstr(gl, "GL_ARB_sync"));
    driDestroyOptionCache(&cache);

    configure(&info, &cache, "+GL_ARB_provoking_vertex", "-GLX_ARB_create_context_robustness", &gl,
              &glx);
    CHECK(!strcmp(glx, GLX_OURS " -GLX_ARB_create_context_robustness"));
    size_t n = strlen(gl);
    CHECK(n > 25 && !strcmp(gl + n - 25, " +GL_ARB_provoking_vertex"));
    CHECK(!strncmp(gl, "-GL_ARB_draw_elements_base_vertex ", 34));
    driDestroyOptionCache(&cache);

    driDestroyOptionInfo(&info);
    printf("PASS: poulsback extension overrides (%u checks)\n", checks);
    return 0;
}

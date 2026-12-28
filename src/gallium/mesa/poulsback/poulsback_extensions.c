// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_extensions.h"
#include "pipe/p_screen.h"
#include "util/u_process.h"
#include "util/xmlconfig.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* gl-extensions.json says why; tests/test_extensions.c compares it with what a context lists. An
 * override cannot hide a name that Mesa enables for every driver; a name that shares its enable
 * with an advertised one is kept. GL_OES_vertex_half_float, a name of OpenGL ES 2, has its own
 * enable by es-half-float-vertex.patch, so GL_ARB_half_float_vertex and GL_NV_half_float stay. */
static const char poulsback_hidden_gl_extensions[] =
    "-GL_ARB_draw_elements_base_vertex "
    "-GL_ARB_explicit_attrib_location -GL_ARB_explicit_uniform_location "
    "-GL_ARB_internalformat_query -GL_ARB_internalformat_query2 "
    "-GL_ARB_provoking_vertex "
    "-GL_ATI_fragment_shader "
    "-GL_ATI_texture_compression_3dc -GL_ATI_texture_env_combine3 "
    "-GL_EXT_gpu_program_parameters -GL_EXT_provoking_vertex "
    "-GL_EXT_shader_integer_mix -GL_EXT_texture_sRGB_decode "
    "-GL_MESA_pack_invert -GL_MESA_window_pos "
    "-GL_NV_copy_image -GL_NV_fog_distance "
    "-GL_NV_texture_env_combine4 "
    "-GL_OES_vertex_half_float";

/* Mesa's client lists GLX_ARB_create_context_robustness only when the X server's GLX provider does
 * too. It is added here, since the screen creates robust contexts (device_reset_status_query)
 * whatever the provider lists. Why the others are hidden: docs/internals/mesa/index.md#glx. */
static const char poulsback_glx_extensions[] =
    "+GLX_ARB_create_context_robustness "
    "-GLX_ARB_fbconfig_float -GLX_EXT_fbconfig_packed_float "
    "-GLX_ARB_framebuffer_sRGB -GLX_EXT_framebuffer_sRGB "
    "-GLX_EXT_create_context_es_profile -GLX_MESA_gl_interop";

/* ioquake3's OpenGL 2 renderer takes RGBA16F render targets wherever it sees this name. It does not
 * act on their framebuffers being unsupported here, and its world stays black. Without the name it
 * takes RGBA8 targets, which render. The name stays for every other program: float textures can be
 * read. These are the engine's file names, without what follows a dot (ioquake3.x86). */
static const char poulsback_float_texture_names[] = " -GL_ARB_texture_float";
static const char *const poulsback_float_target_programs[] = {"ioquake3", "ioquake3_opengl2"};

static bool poulsback_float_target_program(void)
{
    const char *name = util_get_process_name();
    const size_t length = name ? strcspn(name, ".") : 0;
    for (unsigned i = 0; i < ARRAY_SIZE(poulsback_float_target_programs); i++) {
        const char *program = poulsback_float_target_programs[i];
        if (length == strlen(program) && !memcmp(name, program, length))
            return true;
    }
    return false;
}

static const struct {
    const char *option, *ours;
} poulsback_overrides[] = {
    {"mesa_extension_override", poulsback_hidden_gl_extensions},
    {"glx_extension_override", poulsback_glx_extensions},
};

/* Ours come first, then the user's value. Mesa reads the GL override in order, so a user's name
 * after ours wins; GLX applies every disable after every enable, so the GLX names hidden here stay
 * hidden. */
int poulsback_extensions_configure(const struct pipe_screen_config *config)
{
    struct driOptionCache *cache = config ? config->options : NULL;
    if (!cache || !config->options_info)
        return 0;
    /* the loader parses the files only when the driver has not */
    if (!cache->info)
        driParseConfigFiles(cache, config->options_info,
                            &(driConfigFileParseParams){.driverName = "poulsback"});
    for (unsigned i = 0; cache->info && i < 1u << cache->tableSize; i++) {
        const driOptionInfo *option = &cache->info[i];
        const char *ours = NULL;
        if (!option->name || option->type != DRI_STRING)
            continue;
        for (unsigned o = 0; o < sizeof(poulsback_overrides) / sizeof(poulsback_overrides[0]); o++)
            if (!strcmp(option->name, poulsback_overrides[o].option))
                ours = poulsback_overrides[o].ours;
        if (!ours)
            continue;
        const char *program =
            ours == poulsback_hidden_gl_extensions && poulsback_float_target_program()
                ? poulsback_float_texture_names
                : "";
        const char *user = cache->values[i]._string ? cache->values[i]._string : "";
        size_t size = strlen(ours) + strlen(program) + 2 + strlen(user);
        char *value = malloc(size);
        if (!value)
            return -ENOMEM;
        snprintf(value, size, "%s%s%s%s", ours, program, *user ? " " : "", user);
        free(cache->values[i]._string);
        cache->values[i]._string = value;
    }
    return 0;
}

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
 * A compatibility context of the locked Mesa over the capability table's kernel
 * (test_captable_kernel.c) lists the names of gl-extensions.json, no more and no
 * fewer: all of them without an override, all but the class hidden under ours. Its GL_VENDOR is
 * the driver's name, not the one Mesa gives where a driver names none.
 *
 * usage: poulsback-extensions gl-extensions.json */
#include "test_captable.h"
#include "poulsback_extensions.h"
#include "poulsback_public.h"
#include "pipe/p_screen.h"
#include "frontend/api.h"
#include "glapi/glapi/glapi.h"
#include "state_tracker/st_context.h"
#include "util/driconf.h"
#include "util/glheader.h"
#include "util/xmlconfig.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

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

/* The names that FILE gives a class, but for those of the class SKIP: one "NAME": "CLASS" a line. */
static unsigned policy(const char *file, const char *skip, char names[][64], unsigned room)
{
    char line[2048], class[32];
    unsigned count = 0;
    bool inside = false;
    FILE *f = fopen(file, "r");
    CHECK(f);
    while (fgets(line, sizeof(line), f)) {
        if (!inside) {
            inside = !strcmp(line, " \"extensions\": {\n");
            continue;
        }
        if (line[1] == '}')
            break;
        CHECK(count < room);
        CHECK(sscanf(line, " \"%63[^\"]\": \"%31[^\"]\"", names[count], class) == 2);
        count += !skip || strcmp(class, skip);
    }
    CHECK(inside && !fclose(f));
    return count;
}

/* Whether a context with OVERRIDE lists those names. Mesa takes the override once a process, so
 * each runs in a child. */
static bool listed(const char *file, char *override, const char *skip)
{
    fflush(NULL);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (child) {
        int status;
        CHECK(waitpid(child, &status, 0) == child);
        return WIFEXITED(status) && !WEXITSTATUS(status);
    }
    static char names[512][64];
    const unsigned count = policy(file, skip, names, ARRAY_SIZE(names));
    bool found[ARRAY_SIZE(names)] = {false}, same = count > 0;
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    struct pipe_frontend_screen frontend = {.screen = screen};
    /* the loader's default, under which Mesa decompresses LATC2 itself */
    const struct st_context_attribs attribs = {
        .profile = API_OPENGL_COMPAT,
        .options = {.allow_compressed_fallback = true, .mesa_extension_override = override}};
    enum st_context_error error;
    struct st_context *st = st_api_create_context(&frontend, &attribs, &error, NULL);
    CHECK(st && st_api_make_current(st, NULL, NULL));
    const PFNGLGETSTRINGPROC get_string =
        (PFNGLGETSTRINGPROC)_mesa_glapi_get_proc_address("glGetString");
    CHECK(get_string);
    CHECK(!strcmp((const char *)get_string(GL_VENDOR), "poulsback"));
    char *list = strdup((const char *)get_string(GL_EXTENSIONS)), *rest = list;
    for (char *name; (name = strtok_r(rest, " ", &rest));) {
        unsigned i = 0;
        while (i < count && strcmp(name + strlen("GL_"), names[i]))
            i++;
        if (i < count) {
            found[i] = true;
            continue;
        }
        fprintf(stderr, "%s: a context lists %s\n", skip ? "with ours" : "no override", name);
        same = false;
    }
    for (unsigned i = 0; i < count; i++)
        if (!found[i]) {
            fprintf(stderr, "%s: no context lists GL_%s\n", skip ? "with ours" : "no override",
                    names[i]);
            same = false;
        }
    free(list);
    st_destroy_context(st);
    screen->destroy(screen);
    exit(!same);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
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
    CHECK(listed(argv[1], NULL, NULL));
    char *ours = strdup(gl);
    CHECK(listed(argv[1], ours, "hidden"));
    free(ours);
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

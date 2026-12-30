// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The screen's driconf overrides (poulsback_extensions.c): the hidden GL names
 * lead mesa_extension_override, +GLX_ARB_create_context_robustness (the robust
 * contexts device_reset_status_query backs, asserted by poulsback-loader-refusal)
 * and the hidden GLX names lead glx_extension_override, and a user's value
 * follows each, so a user's -GLX_ARB_create_context_robustness still wins (Mesa
 * applies disables last). GL_EXT_EGL_image_storage (mpv's VA-API interop on desktop
 * GL) and its _compression name stay visible. A NULL config is left alone. No GPU or loader: the option
 * cache is the loader's, built from the same descriptions. MESA_EXTENSION_OVERRIDE, which Mesa takes
 * instead of the driconf value, and MESA_PROCESS_NAME and MESA_DRICONF_EXECUTABLE_OVERRIDE, which
 * rename a process, are removed from the environment first.
 *
 * A compatibility context of the locked Mesa over the capability table's kernel
 * (test_captable_kernel.c) lists the names of gl-extensions.json, no more and no
 * fewer: all of them without an override, all but the class hidden under ours. Its GL_VENDOR is
 * the driver's name, not the one Mesa gives where a driver names none. Both names for the memory
 * read the kernel's limit and what is free of it now, which a new texture lowers. A shader's read
 * with the gradients of its own coordinate becomes a plain one, but not under a projector.
 *
 * A process under each file name of ioquake3's client gets no GL_ARB_texture_float, one under
 * another name does, and a user's .drirc brings the name back. Each is this program again under
 * that name, which reads the driconf files as an application does.
 *
 * usage: poulsback-extensions gl-extensions.json */
#include "test_captable.h"
#include "poulsback_extensions.h"
#include "poulsback_public.h"
#include "pipe/p_screen.h"
#include "util/driconf.h"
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
#include "test_gl_context.h"
#include "main/shader_types.h"
#include "nir_builder.h"
#include "program/prog_parameter.h"
#include "state_tracker/st_nir.h"

/* float_textures()'s exit codes; a failed CHECK exits with 1 */
enum { NO_FLOAT_TEXTURES = 10, FLOAT_TEXTURES };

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

/* The names that a context with OVERRIDE lists, to be freed. */
static char *context_names(char *override)
{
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
    char *names = strdup((const char *)get_string(GL_EXTENSIONS));
    CHECK(names);
    st_destroy_context(st);
    st_screen_destroy(&frontend);
    screen->destroy(screen);
    return names;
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
    char *list = context_names(override), *rest = list;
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
    exit(!same);
}

/* The state tracker can use the sampler's own gradients only when both derivatives are of the
 * coordinate it samples: the cube's own here, not a scaled one, and not those of a coordinate that
 * a projector divides. After the window Y transform that identity would be lost. */
static void own_gradients(struct pipe_screen *screen)
{
    enum { OWN, SCALED, PROJECTED, KINDS };
    for (unsigned kind = OWN; kind < KINDS; kind++) {
        const unsigned dims = kind == PROJECTED ? 2 : 3;
        nir_builder b = nir_builder_init_simple_shader(
            MESA_SHADER_FRAGMENT, screen->nir_options[MESA_SHADER_FRAGMENT], "own gradients");
        nir_def *zero = nir_imm_int(&b, 0);
        nir_def *bary = nir_load_barycentric_pixel(&b, 32, .interp_mode = INTERP_MODE_SMOOTH);
        nir_def *varying = nir_load_interpolated_input(
            &b, 3, 32, bary, zero, .dest_type = nir_type_float32,
            .io_semantics = {.location = VARYING_SLOT_VAR0, .num_slots = 1});
        nir_def *coord = nir_trim_vector(&b, varying, dims);
        nir_def *dy = nir_ddy(&b, coord);
        if (kind == SCALED)
            dy = nir_fmul_imm(&b, dy, 2.0f);
        nir_tex_instr *tex = nir_tex_instr_create(b.shader, kind == PROJECTED ? 4 : 3);
        tex->op = nir_texop_txd;
        tex->sampler_dim = kind == PROJECTED ? GLSL_SAMPLER_DIM_2D : GLSL_SAMPLER_DIM_CUBE;
        tex->coord_components = dims;
        tex->dest_type = nir_type_float32;
        tex->src[0] = nir_tex_src_for_ssa(nir_tex_src_coord, coord);
        tex->src[1] = nir_tex_src_for_ssa(nir_tex_src_ddx, nir_ddx(&b, coord));
        tex->src[2] = nir_tex_src_for_ssa(nir_tex_src_ddy, dy);
        if (kind == PROJECTED)
            tex->src[3] = nir_tex_src_for_ssa(nir_tex_src_projector, nir_channel(&b, varying, 2));
        nir_def_init(&tex->instr, &tex->def, 4, 32);
        nir_builder_instr_insert(&b, &tex->instr);
        nir_store_output(&b, &tex->def, zero, .write_mask = 15, .src_type = nir_type_float32,
                         .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
        b.shader->info.io_lowered = true;
        nir_validate_shader(b.shader, "own gradients before Y transform");
        struct gl_program prog = {.Parameters = _mesa_new_parameter_list()};
        st_nir_lower_wpos_ytransform(b.shader, &prog, screen);
        nir_validate_shader(b.shader, "own gradients after Y transform");
        CHECK(tex->op == (kind == OWN ? nir_texop_tex : nir_texop_txd));
        _mesa_free_parameter_list(prog.Parameters);
        ralloc_free(b.shader);
    }
}

/* GL_NVX_gpu_memory_info and GL_ATI_meminfo, in KiB, before and after a texture of 4 MiB. */
static void memory(void)
{
    static const GLenum pools[] = {GL_VBO_FREE_MEMORY_ATI, GL_TEXTURE_FREE_MEMORY_ATI,
                                   GL_RENDERBUFFER_FREE_MEMORY_ATI};
    const GLint limit = 288 * 1024;
    struct pipe_frontend_screen frontend = {
        .screen = poulsback_drm_screen_create(captable_device(), NULL)};
    CHECK(frontend.screen);
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    own_gradients(frontend.screen);
    GLint before = 0;
    for (unsigned textures = 0; textures < 2; textures++) {
        const GLint room = limit - (GLint)(captable_bytes() / 1024);
        GLint dedicated, total, now, evictions, evicted, pool[4];
        GL(GetIntegerv)(GL_GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX, &dedicated);
        GL(GetIntegerv)(GL_GPU_MEMORY_INFO_TOTAL_AVAILABLE_MEMORY_NVX, &total);
        GL(GetIntegerv)(GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX, &now);
        GL(GetIntegerv)(GL_GPU_MEMORY_INFO_EVICTION_COUNT_NVX, &evictions);
        GL(GetIntegerv)(GL_GPU_MEMORY_INFO_EVICTED_MEMORY_NVX, &evicted);
        CHECK(dedicated == limit && total == limit && now == room && !evictions && !evicted);
        for (unsigned i = 0; i < ARRAY_SIZE(pools); i++) {
            GL(GetIntegerv)(pools[i], pool);
            CHECK(pool[0] == room && pool[1] == room && !pool[2] && !pool[3]);
        }
        CHECK(!textures || room <= before - 4096);
        before = room;
        gl_target(1024);
    }
    CHECK(GL(GetError)() == GL_NO_ERROR);
    st_destroy_context(st);
    st_screen_destroy(&frontend);
    frontend.screen->destroy(frontend.screen);
}

/* What run() starts: whether this process, under its name, is offered float textures. */
static int float_textures(void)
{
    driOptionCache info, cache;
    const char *gl, *glx;
    driParseOptionInfo(&info, descriptions, ARRAY_SIZE(descriptions));
    configure(&info, &cache, NULL, NULL, &gl, &glx);
    CHECK(!strcmp(glx, GLX_OURS));
    char *override = strdup(gl), *list = context_names(override), *rest = list;
    bool arb = false, ati = false;
    for (char *name; (name = strtok_r(rest, " ", &rest));) {
        arb |= !strcmp(name, "GL_ARB_texture_float");
        ati |= !strcmp(name, "GL_ATI_texture_float");
    }
    CHECK(arb == ati); /* one enable in Mesa */
    free(list);
    free(override);
    driDestroyOptionCache(&cache);
    driDestroyOptionInfo(&info);
    return arb ? FLOAT_TEXTURES : NO_FLOAT_TEXTURES;
}

/* What float_textures() returns in a process started as ARGV0 whose .drirc lies in HOME. */
static int run(const char *argv0, const char *home)
{
    fflush(NULL);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        setenv("HOME", home, 1);
        execl("/proc/self/exe", argv0, (char *)NULL);
        _exit(1);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status));
    return WEXITSTATUS(status);
}

/* programs()'s folder, removed at every exit, a failed CHECK's too */
static char home[] = "poulsback-extensions-XXXXXX", drirc[sizeof(home) + sizeof("/.drirc")];
static void remove_home(void)
{
    unlink(drirc);
    rmdir(home);
}

static void programs(void)
{
    static const char *const engine[] = {"/usr/lib/ioquake3/ioquake3", "ioquake3", "./ioquake3.x86",
                                         "./ioquake3.x86_64", "./ioquake3_opengl2.x86"};
    static const char *const others[] = {"/usr/bin/glxgears", "/usr/lib/ioquake3/other", "ioquake",
                                         "ioquake3-tool"};
    CHECK(mkdtemp(home));
    snprintf(drirc, sizeof(drirc), "%s/.drirc", home);
    CHECK(!atexit(remove_home));
    for (unsigned i = 0; i < ARRAY_SIZE(engine); i++)
        CHECK(run(engine[i], home) == NO_FLOAT_TEXTURES);
    for (unsigned i = 0; i < ARRAY_SIZE(others); i++)
        CHECK(run(others[i], home) == FLOAT_TEXTURES);

    FILE *f = fopen(drirc, "w");
    CHECK(f);
    fputs("<driconf><device driver=\"poulsback\"><application name=\"engine\" "
          "executable=\"ioquake3\"><option name=\"mesa_extension_override\" "
          "value=\"+GL_ARB_texture_float\"/></application></device></driconf>\n",
          f);
    CHECK(!fclose(f));
    CHECK(run("ioquake3", home) == FLOAT_TEXTURES);
    CHECK(run("ioquake3.x86", home) == NO_FLOAT_TEXTURES); /* driconf takes the whole name */
}

int main(int argc, char **argv)
{
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    unsetenv("MESA_EXTENSION_OVERRIDE");
    unsetenv("MESA_PROCESS_NAME");
    unsetenv("MESA_DRICONF_EXECUTABLE_OVERRIDE");
    if (argc == 1)
        return float_textures();
    CHECK(argc == 2);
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
    memory();
    programs();
    printf("PASS: poulsback extension overrides (%u checks)\n", checks);
    return 0;
}

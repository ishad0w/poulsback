// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Vertex arrays of GL_HALF_FLOAT through GL contexts of the locked Mesa on the product's screen,
 * over the capability table's kernel (test_captable_kernel.c), under the driver's own extension
 * override. An OpenGL ES 2 context does not list GL_OES_vertex_half_float and refuses its type;
 * with the user's own "+" for the name, or with no override at all, as under a driver that hides
 * nothing (es-half-float-vertex.patch), it lists and takes it. An OpenGL context lists its names,
 * and there the driver takes every draw with the layout that unpacks halves
 * (tests/unit/test_sgx535_vertex.c runs its words), and what its elements name for each corner has
 * the value of the application's half floats. That is every one of the 65536 (a NaN stays one),
 * and one to four components at even and odd offsets and strides, from a buffer and from the
 * client's memory, without indices, with near ones and with ones far apart. A function of
 * GL_NV_half_float sets a current value.
 *
 * usage: poulsback-half-floats */
#include "test_captable.h"
#include "poulsback_context_private.h"
#include "poulsback_extensions.h"
#include "poulsback_metrics.h"
#include "poulsback_public.h"
#include "util/driconf.h"
#include "util/format/u_format.h"
#include "util/xmlconfig.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
#include "test_gl_context.h"

#define ROWS 16384u
/* An array as the application gives it: COMPONENTS of TYPE, a row each STRIDE bytes from DATA. */
struct array {
    const uint8_t *data;
    GLint components;
    GLenum type;
    GLsizei stride;
};
static struct array expected[2]; /* of the position and of texture coordinate 0 */
static const GLushort *list;     /* the draw's indices, or NULL */
static unsigned draws, corners, skips;

void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    (void)what;
    fprintf(stderr, "skipped: %s\n", why ? why : "");
    skips++;
}

/* GL 2.1 with GL_ARB_half_float_vertex, 2.1.2: the value of the 16 bits H */
static float half_value(unsigned h)
{
    const int exponent = (int)(h >> 10 & 31u);
    const float mantissa = (float)(h & 1023u);
    const float v = exponent == 31 ? (mantissa != 0.0f ? NAN : INFINITY)
                    : exponent     ? ldexpf(1024.0f + mantissa, exponent - 25)
                                   : ldexpf(mantissa, -24);
    return h & 0x8000u ? -v : v;
}
static void application_value(const struct array *a, unsigned row, float out[4])
{
    const uint8_t *from = a->data + (size_t)row * (size_t)a->stride;
    out[0] = out[1] = out[2] = 0.0f, out[3] = 1.0f;
    for (GLint k = 0; k < a->components; k++) {
        uint16_t half;
        if (a->type == GL_FLOAT) {
            memcpy(&out[k], from + 4 * k, 4);
            continue;
        }
        memcpy(&half, from + 2 * k, 2);
        out[k] = half_value(half);
    }
}
static bool same_value(float a, float b)
{
    return a != a ? b != b : !memcmp(&a, &b, sizeof(a));
}

static pipe_draw_func real_draw;
/* What the bound elements name for each corner, against the application's arrays. */
static void spy_draw(struct pipe_context *p, const struct pipe_draw_info *info, unsigned drawid,
                     const struct pipe_draw_indirect_info *indirect,
                     const struct pipe_draw_start_count_bias *draw, unsigned n)
{
    const struct poulsback_context *c = (const struct poulsback_context *)p;
    const struct state *ve = c->bound[ELEMENTS];
    CHECK(n == 1 && !indirect && draw->count == corners && ve && ve->u.ve.count == 2);
    CHECK(!info->index_size || (info->index_size == 2 && info->has_user_indices));
    for (unsigned i = 0; i < 2; i++) {
        const struct pipe_vertex_element *e = &ve->u.ve.element[i];
        const struct pipe_vertex_buffer *vb = &c->vb[e->vertex_buffer_index];
        const void *data = vb->buffer.user;
        size_t bytes;
        CHECK(e->vertex_buffer_index < c->vb_count);
        /* the vertex program unpacks the halves; Mesa converts nothing */
        CHECK(ve->u.ve.components[i] ==
              (expected[i].components | (expected[i].type == GL_FLOAT ? 0u : SGX535_VERTEX_HALF)));
        CHECK(vb->is_user_buffer ||
              !poulsback_resource_buffer_borrow(vb->buffer.resource, &data, &bytes));
        for (unsigned corner = 0; corner < corners; corner++) {
            const unsigned at = draw->start + corner;
            const int64_t row =
                info->index_size
                    ? (int64_t)((const GLushort *)info->index.user)[at] + draw->index_bias
                    : (int64_t)at;
            float handed[4], given[4];
            util_format_unpack_rgba(
                e->src_format, handed,
                (const uint8_t *)data + vb->buffer_offset + e->src_offset + row * e->src_stride, 1);
            application_value(&expected[i], list ? list[corner] : corner, given);
            for (unsigned k = 0; k < 4; k++)
                if (!same_value(given[k], handed[k])) {
                    fprintf(stderr, "input %u, corner %u, component %u: %a for %a, as %s\n", i,
                            corner, k, handed[k], given[k], util_format_name(e->src_format));
                    exit(1);
                }
        }
    }
    draws++;
    real_draw(p, info, drawid, indirect, draw, n);
}

/* The arrays EXPECTED, both in one buffer or both in the client's memory, drawn as points. */
static void draw_points(const GLushort *indices, unsigned count, const GLuint *buffer)
{
    const uint8_t *base[2] = {expected[0].data, expected[1].data};
    if (buffer) {
        const size_t bytes = (size_t)ROWS * 24u;
        for (unsigned i = 0; i < 2; i++) {
            GL(BindBuffer)(GL_ARRAY_BUFFER, buffer[i]);
            GL(BufferData)(GL_ARRAY_BUFFER, (GLsizeiptr)bytes, base[i], GL_STATIC_DRAW);
            base[i] = NULL;
        }
    }
    GL(BindBuffer)(GL_ARRAY_BUFFER, buffer ? buffer[0] : 0);
    GL(VertexPointer)(expected[0].components, expected[0].type, expected[0].stride, base[0]);
    GL(BindBuffer)(GL_ARRAY_BUFFER, buffer ? buffer[1] : 0);
    GL(TexCoordPointer)(expected[1].components, expected[1].type, expected[1].stride, base[1]);
    list = indices, corners = count;
    const unsigned before = draws;
    if (indices)
        GL(DrawElements)(GL_POINTS, (GLsizei)count, GL_UNSIGNED_SHORT, indices);
    else
        GL(DrawArrays)(GL_POINTS, 0, (GLsizei)count);
    GL(Finish)();
    CHECK(GL(GetError)() == GL_NO_ERROR && draws == before + 1 && !skips);
}

/* As many attributes as there are, or one less, every component read for the position and again for
 * the colour: more unpacked values than the vertex program has temporaries. The draw is taken. */
static void draw_sixteen(const void *data)
{
    for (unsigned count = 15; count <= 16; count++)
        for (unsigned normalized = 0; normalized < 2; normalized++) {
            char *text = NULL;
            size_t bytes = 0;
            FILE *out = open_memstream(&text, &bytes);
            CHECK(out);
            for (unsigned i = 0; i < count; i++)
                fprintf(out, "attribute vec4 a%u; ", i);
            fprintf(out, "void main() { gl_Position = a0");
            for (unsigned i = 1; i < count; i++)
                fprintf(out, " + a%u", i);
            fprintf(out, "; gl_FrontColor = a0 * a0");
            for (unsigned i = 1; i < count; i++)
                fprintf(out, " + a%u * a%u", i, i);
            fprintf(out, "; }");
            CHECK(!fclose(out) && text);
            const char *source = text;
            const GLuint shader = GL(CreateShader)(GL_VERTEX_SHADER), program = GL(CreateProgram)();
            GL(ShaderSource)(shader, 1, &source, NULL);
            free(text);
            GL(CompileShader)(shader);
            GL(AttachShader)(program, shader);
            GL(LinkProgram)(program);
            GL(UseProgram)(program);
            GL(DisableClientState)(GL_VERTEX_ARRAY);
            GL(DisableClientState)(GL_TEXTURE_COORD_ARRAY);
            GL(BindBuffer)(GL_ARRAY_BUFFER, 0);
            for (unsigned i = 0; i < 16; i++) {
                GL(VertexAttribPointer)(i, 4, normalized ? GL_SHORT : GL_HALF_FLOAT, GL_TRUE, 0,
                                        data);
                (i < count ? GL(EnableVertexAttribArray) : GL(DisableVertexAttribArray))(i);
            }
            GL(DrawArrays)(GL_POINTS, 0, 9);
            GL(Finish)();
            CHECK(GL(GetError)() == GL_NO_ERROR && !skips);
            draws++;
        }
}

static struct st_context *context(struct pipe_frontend_screen *frontend, gl_api api, char *override)
{
    const struct st_context_attribs attribs = {.profile = api,
                                               .options = {.mesa_extension_override = override}};
    enum st_context_error error;
    struct st_context *st = st_api_create_context(frontend, &attribs, &error, NULL);
    CHECK(st && st_api_make_current(st, NULL, NULL));
    return st;
}
static bool lists(const char *name)
{
    return strstr((const char *)GL(GetString)(GL_EXTENSIONS), name) != NULL;
}

/* The driver's override into CACHE, with USER's value (or NULL) as a loader that has read the
 * driconf files gives it. */
static char *configured(driOptionCache *info, driOptionCache *cache, const char *user)
{
    const struct pipe_screen_config config = {.options = cache, .options_info = info};
    *cache = (driOptionCache){0};
    if (user) {
        driParseConfigFiles(cache, info, &(driConfigFileParseParams){.driverName = "poulsback"});
        for (unsigned i = 0; i < 1u << cache->tableSize; i++)
            if (cache->info[i].name && !strcmp(cache->info[i].name, "mesa_extension_override")) {
                free(cache->values[i]._string);
                cache->values[i]._string = strdup(user);
            }
    }
    CHECK(!poulsback_extensions_configure(&config));
    return driQueryOptionstr(cache, "mesa_extension_override");
}
/* An OpenGL ES 2 context lists the name if LISTED, and takes its type only then. */
static void es2(struct pipe_frontend_screen *frontend, char *override, bool listed)
{
    struct st_context *st = context(frontend, API_OPENGLES2, override);
    CHECK(!strncmp((const char *)GL(GetString)(GL_VERSION), "OpenGL ES 2.0 ", 14));
    CHECK(lists("GL_OES_vertex_half_float ") == listed);
    CHECK(!lists("GL_ARB_half_float_vertex ") && !lists("GL_NV_half_float "));
    GL(VertexAttribPointer)(1, 2, GL_HALF_FLOAT_OES, GL_FALSE, 0, NULL);
    CHECK(GL(GetError)() == (listed ? GL_NO_ERROR : GL_INVALID_ENUM));
    CHECK(GL(GetError)() == GL_NO_ERROR);
    st_destroy_context(st);
}

int main(void)
{
    static const driOptionDescription descriptions[] = {
        DRI_CONF_SECTION_MISCELLANEOUS DRI_CONF_MESA_EXTENSION_OVERRIDE() DRI_CONF_SECTION_END};
    /* NULL: no override, the driver's neither, so Mesa's own default */
    static const char *const asked[] = {NULL, "+GL_OES_vertex_half_float",
                                        "+GL_OES_vertex_half_float -GL_ARB_half_float_vertex"};
    driOptionCache info, cache;
    driParseOptionInfo(&info, descriptions, ARRAY_SIZE(descriptions));
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    unsetenv("MESA_EXTENSION_OVERRIDE");
    /* Mesa takes the override once a process: each of these in a child */
    for (unsigned k = 0; k < ARRAY_SIZE(asked); k++) {
        fflush(NULL);
        const pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            struct pipe_frontend_screen frontend = {
                .screen = poulsback_drm_screen_create(captable_device(), NULL)};
            CHECK(frontend.screen);
            es2(&frontend, asked[k] ? configured(&info, &cache, asked[k]) : NULL, true);
            struct st_context *st = context(&frontend, API_OPENGL_COMPAT, NULL);
            const bool desktop = k < 2;
            CHECK(lists("GL_ARB_half_float_vertex ") == desktop &&
                  lists("GL_NV_half_float ") == desktop);
            st_destroy_context(st);
            _exit(0);
        }
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    }
    char *override = configured(&info, &cache, NULL);
    struct pipe_frontend_screen frontend = {
        .screen = poulsback_drm_screen_create(captable_device(), NULL)};
    CHECK(frontend.screen);

    es2(&frontend, override, false);

    struct st_context *st = context(&frontend, API_OPENGL_COMPAT, override);
    CHECK(lists("GL_ARB_half_float_vertex ") && lists("GL_NV_half_float "));
    real_draw = st->pipe->draw_vbo;
    st->pipe->draw_vbo = spy_draw;
    gl_target(64);
    static const char *const text =
        "void main() { gl_Position = gl_Vertex; gl_FrontColor = gl_MultiTexCoord0; }";
    const GLuint shader = GL(CreateShader)(GL_VERTEX_SHADER), program = GL(CreateProgram)();
    GL(ShaderSource)(shader, 1, &text, NULL);
    GL(CompileShader)(shader);
    GL(AttachShader)(program, shader);
    GL(LinkProgram)(program);
    GL(UseProgram)(program);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(EnableClientState)(GL_TEXTURE_COORD_ARRAY);
    GLuint buffers[2];
    GL(GenBuffers)(2, buffers);
    CHECK(GL(GetError)() == GL_NO_ERROR);

    /* GL_NV_half_float's own functions: 1.5, -2^-24, 65504 and -0 */
    static const float current[4] = {1.5f, -0x1p-24f, 65504.0f, -0.0f};
    float got[4];
    GL(MultiTexCoord4hNV)(GL_TEXTURE0, 0x3e00, 0x8001, 0x7bff, 0x8000);
    GL(GetFloatv)(GL_CURRENT_TEXTURE_COORDS, got);
    CHECK(GL(GetError)() == GL_NO_ERROR && !memcmp(got, current, sizeof(got)));

    /* every half, four a row, beside a float position */
    static uint16_t all[4u * ROWS + 256u];
    static float positions[4u * ROWS + 256u];
    for (unsigned i = 0; i < ARRAY_SIZE(all); i++)
        all[i] = (uint16_t)i, positions[i] = (float)(i % 7u) / 8.0f;
    static uint8_t bytes[2][24u * ROWS + 16u];
    memcpy(bytes[0], positions, sizeof(positions));
    memcpy(bytes[1], all, sizeof(all));
    for (unsigned k = 0; k < 2; k++) {
        expected[0] = (struct array){bytes[0], 4, GL_FLOAT, 16};
        expected[1] = (struct array){bytes[1], 4, GL_HALF_FLOAT, 8};
        draw_points(NULL, ROWS, k ? buffers : NULL);
    }

    /* the layouts: rows of ordinary halves whose bytes all differ, wherever a row starts */
    static const GLushort near[] = {3, 1, 2, 4, 1, 0}, far[] = {5, 16000, 2};
    static const struct {
        const GLushort *indices;
        unsigned count;
    } orders[] = {{NULL, 9}, {near, ARRAY_SIZE(near)}, {far, ARRAY_SIZE(far)}};
    for (unsigned i = 0; i < sizeof(bytes[0]); i++)
        bytes[0][i] = (uint8_t)(0x11u + i * 5u % 97u),
        bytes[1][i] = (uint8_t)(0x12u + i * 7u % 89u);
    static const unsigned offsets[] = {0, 1, 2, 6}, gaps[] = {0, 1, 2, 4, 7};
    for (GLint n = 1; n <= 4; n++)
        for (unsigned o = 0; o < ARRAY_SIZE(offsets); o++)
            for (unsigned g = 0; g < ARRAY_SIZE(gaps); g++)
                for (unsigned d = 0; d < ARRAY_SIZE(orders); d++)
                    for (unsigned k = 0; k < 2; k++) {
                        expected[0] = (struct array){bytes[0] + offsets[o], MAX2(n, 2),
                                                     GL_HALF_FLOAT, 2 * MAX2(n, 2) + (int)gaps[g]};
                        expected[1] = (struct array){bytes[1] + offsets[o], n, GL_HALF_FLOAT,
                                                     2 * n + (int)gaps[g]};
                        draw_points(orders[d].indices, orders[d].count, k ? buffers : NULL);
                    }

    st->pipe->draw_vbo = real_draw;
    draw_sixteen(bytes[1]);

    CHECK(st_api_make_current(NULL, NULL, NULL));
    st_destroy_context(st);
    st_screen_destroy(&frontend);
    frontend.screen->destroy(frontend.screen);
    driDestroyOptionCache(&cache);
    driDestroyOptionInfo(&info);
    printf("poulsback-half-floats: %u draws, PASS\n", draws);
    return 0;
}

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The plain draws whose instructions tools/draw_price.py counts under callgrind and compares with
 * draw-price.txt: what a game's draw costs the CPU in Mesa and this driver, through a real GL
 * context of the locked Mesa on the product's screen, over the capability table's kernel
 * (test_captable_kernel.c). None of them but the smooth points has a rare feature, so a test for one
 * that runs in every draw shows here, but for what it leaves to the C library, such as a long memcmp.
 *
 * price_KIND makes the draws that are counted and nothing else: the caches and the variants have
 * settled before it, in two frames of the same draws, and the frame it draws into is open. Without
 * callgrind the fixture checks that each call became the hardware draws it should, that none was
 * skipped and that GL saw no error.
 *
 * usage: poulsback-draw-price */
#include "test_captable.h"
#include "poulsback_context_private.h"
#include "poulsback_metrics.h"
#include "poulsback_public.h"
#include "pipe/p_screen.h"
#include <stdio.h>
#include <stdlib.h>
#if __has_include(<valgrind/callgrind.h>)
#include <valgrind/callgrind.h>
#else
#define CALLGRIND_START_INSTRUMENTATION
#define CALLGRIND_STOP_INSTRUMENTATION
#define CALLGRIND_DUMP_STATS_AT(name) (void)(name)
#endif

static const char *title = "setup";
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: %s: CHECK failed: %s\n", __FILE__, __LINE__, title, #x);       \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
#include "test_gl_context.h"

/* the hardware draws and the skipped ones */
static unsigned drawn, skipped;
int __real_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *,
                                        const struct poulsback_frame_shape *,
                                        const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *,
                                        const struct poulsback_frame_shape *,
                                        const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *r,
                                        const struct poulsback_frame_shape *shape,
                                        const struct poulsback_frame_gpu_draw *g)
{
    drawn++;
    return __real_poulsback_ws_render_draw_gpu(r, shape, g);
}
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    skipped++;
    fprintf(stderr, "%s: skipped: %s\n", title, why ? why : "");
    __real_poulsback_metrics_skipped(what, why);
}

/* GL calls by their pointers, looked up once */
#define CALLS(X)                                                                                   \
    X(ActiveTexture)                                                                               \
    X(Begin)                                                                                       \
    X(BindTexture)                                                                                 \
    X(BlendFunc)                                                                                   \
    X(ClientActiveTexture)                                                                         \
    X(Color4f)                                                                                     \
    X(DepthFunc)                                                                                   \
    X(DepthMask)                                                                                   \
    X(Disable)                                                                                     \
    X(DisableClientState)                                                                          \
    X(DrawArrays)                                                                                  \
    X(DrawElements)                                                                                \
    X(Enable)                                                                                      \
    X(EnableClientState)                                                                           \
    X(End)                                                                                         \
    X(FramebufferRenderbuffer)                                                                     \
    X(TexCoord2f)                                                                                  \
    X(TexCoordPointer)                                                                             \
    X(TexImage2D)                                                                                  \
    X(Uniform4f)                                                                                   \
    X(UniformMatrix4fv)                                                                            \
    X(Vertex3f)                                                                                    \
    X(VertexPointer)
#define DECLARE(name) static __typeof__(&gl##name) name;
CALLS(DECLARE)

enum { SIZE = 64, TEXTURES = 16, CORNERS = 24, INDICES = 3 * (CORNERS - 2) };
struct vertex {
    float position[3], coordinate[2][2];
    GLubyte colour[4];
};
static struct vertex vertices[CORNERS];
static GLuint indices[INDICES];
static GLuint texture[TEXTURES], buffer, elements, program;
static GLint tint, place;

/* A triangle by an element buffer, which the driver never collects; nothing changes between two. */
__attribute__((noipa)) static void price_plain(unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        DrawElements(GL_TRIANGLES, 3, GL_UNSIGNED_INT, (void *)(sizeof(GLuint) * 3 * (i & 7)));
}
/* A strip of a buffer; nothing changes between two, so the driver collects the calls. */
__attribute__((noipa)) static void price_joined(unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        DrawArrays(GL_TRIANGLE_STRIP, 4 * (i & 3), 4);
}
/* Points of a buffer; nothing changes between two. The driver collects the calls of aliased points and
 * draws those of smooth ones at once, as sprites. */
__attribute__((noipa)) static void price_points(unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        DrawArrays(GL_POINTS, 4 * (i & 3), 4);
}
/* A triangle from a buffer, under another texture each. */
__attribute__((noipa)) static void price_texture(unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        BindTexture(GL_TEXTURE_2D, texture[i % TEXTURES]);
        DrawArrays(GL_TRIANGLES, 3 * (i & 7), 3);
    }
}
/* A triangle from a buffer, by a GLSL program with another matrix and another colour each. */
__attribute__((noipa)) static void price_uniform(unsigned n)
{
    static unsigned value;
    for (unsigned i = 0; i < n; i++, value++) {
        const float x = (float)(value & 0xffff) / 65536.0f;
        const float matrix[16] = {[0] = 1, [5] = 1, [10] = 1, [15] = 1, [12] = x};
        UniformMatrix4fv(place, 1, GL_FALSE, matrix);
        Uniform4f(tint, x, 1.0f - x, 0.5f, 1);
        DrawArrays(GL_TRIANGLES, 3 * (i & 7), 3);
    }
}
/* As id Tech 3 draws a surface, from client arrays: its texture times the light map, then a blended
 * stage of another texture under the vertex colours where the depth is equal. Two draws. */
__attribute__((noipa)) static void price_arrays(unsigned n)
{
    for (unsigned i = 0; i < n; i += 2) {
        ActiveTexture(GL_TEXTURE1), ClientActiveTexture(GL_TEXTURE1);
        Enable(GL_TEXTURE_2D);
        BindTexture(GL_TEXTURE_2D, texture[(i >> 1) % 4]);
        EnableClientState(GL_TEXTURE_COORD_ARRAY);
        TexCoordPointer(2, GL_FLOAT, sizeof(struct vertex), vertices[0].coordinate[1]);
        ActiveTexture(GL_TEXTURE0), ClientActiveTexture(GL_TEXTURE0);
        BindTexture(GL_TEXTURE_2D, texture[4 + (i >> 1) % 8]);
        TexCoordPointer(2, GL_FLOAT, sizeof(struct vertex), vertices[0].coordinate[0]);
        VertexPointer(3, GL_FLOAT, sizeof(struct vertex), vertices[0].position);
        DisableClientState(GL_COLOR_ARRAY);
        Color4f(1, 1, 1, 1);
        Disable(GL_BLEND);
        DepthMask(GL_TRUE), DepthFunc(GL_LEQUAL);
        DrawElements(GL_TRIANGLES, INDICES, GL_UNSIGNED_INT, indices);

        ActiveTexture(GL_TEXTURE1), ClientActiveTexture(GL_TEXTURE1);
        Disable(GL_TEXTURE_2D);
        DisableClientState(GL_TEXTURE_COORD_ARRAY);
        ActiveTexture(GL_TEXTURE0), ClientActiveTexture(GL_TEXTURE0);
        BindTexture(GL_TEXTURE_2D, texture[12 + (i >> 1) % 4]);
        EnableClientState(GL_COLOR_ARRAY);
        Enable(GL_BLEND), BlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        DepthMask(GL_FALSE), DepthFunc(GL_EQUAL);
        DrawElements(GL_TRIANGLES, INDICES, GL_UNSIGNED_INT, indices);
    }
}
/* As Quake draws a polygon: glBegin with four corners under another texture each. */
__attribute__((noipa)) static void price_begin(unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        BindTexture(GL_TEXTURE_2D, texture[i % TEXTURES]);
        Begin(GL_TRIANGLE_STRIP);
        for (unsigned k = 0; k < 4; k++) {
            const struct vertex *v = &vertices[4 * (i & 3) + k];
            TexCoord2f(v->coordinate[0][0], v->coordinate[0][1]);
            Vertex3f(v->position[0], v->position[1], v->position[2]);
        }
        End();
    }
}

static const char vertex_text[] = "uniform mat4 place;\n"
                                  "void main() {\n"
                                  "    gl_Position = place * gl_Vertex;\n"
                                  "    gl_TexCoord[0] = gl_MultiTexCoord0;\n"
                                  "}\n";
static const char fragment_text[] =
    "uniform sampler2D image;\n"
    "uniform vec4 tint;\n"
    "void main() {\n"
    "    gl_FragColor = tint * texture2D(image, gl_TexCoord[0].st);\n"
    "}\n";
static GLuint shader(GLenum stage, const char *text)
{
    const GLuint s = GL(CreateShader)(stage);
    GLint good = 0;
    GL(ShaderSource)(s, 1, &text, NULL);
    GL(CompileShader)(s);
    GL(GetShaderiv)(s, GL_COMPILE_STATUS, &good);
    CHECK(good);
    return s;
}
static void setup(void)
{
#define LOOK_UP(name) name = GL(name);
    CALLS(LOOK_UP)
    GLuint depth;
    gl_target(SIZE);
    GL(GenRenderbuffers)(1, &depth);
    GL(BindRenderbuffer)(GL_RENDERBUFFER, depth);
    GL(RenderbufferStorage)(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, SIZE, SIZE);
    FramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    CHECK(GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);

    static GLubyte pixels[SIZE * SIZE * 4];
    memset(pixels, 77, sizeof(pixels));
    GL(GenTextures)(TEXTURES, texture);
    for (unsigned i = 0; i < TEXTURES; i++) {
        BindTexture(GL_TEXTURE_2D, texture[i]);
        for (int level = 0; SIZE >> level; level++)
            TexImage2D(GL_TEXTURE_2D, level, GL_RGBA8, SIZE >> level, SIZE >> level, 0, GL_RGBA,
                       GL_UNSIGNED_BYTE, pixels);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
    }
    BindTexture(GL_TEXTURE_2D, texture[0]);

    for (unsigned i = 0; i < CORNERS; i++) {
        const float x = (float)(i & 1), y = (float)(i >> 1 & 1);
        vertices[i] =
            (struct vertex){{x - 0.5f, y - 0.5f, 0.1f}, {{x, y}, {y, x}}, {200, 200, 200, 255}};
    }
    for (unsigned i = 0; i < INDICES; i++)
        indices[i] = i / 3 + i % 3;
    GL(GenBuffers)(1, &buffer);
    GL(BindBuffer)(GL_ARRAY_BUFFER, buffer);
    GL(BufferData)(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
    GL(GenBuffers)(1, &elements);
    GL(BindBuffer)(GL_ELEMENT_ARRAY_BUFFER, elements);
    GL(BufferData)(GL_ELEMENT_ARRAY_BUFFER, sizeof(indices), indices, GL_STATIC_DRAW);
    VertexPointer(3, GL_FLOAT, sizeof(struct vertex), (void *)offsetof(struct vertex, position));
    TexCoordPointer(2, GL_FLOAT, sizeof(struct vertex),
                    (void *)offsetof(struct vertex, coordinate));
    EnableClientState(GL_VERTEX_ARRAY);
    EnableClientState(GL_TEXTURE_COORD_ARRAY);
    Enable(GL_TEXTURE_2D);
    Enable(GL_DEPTH_TEST);
    DepthFunc(GL_LEQUAL);
    GL(CullFace)(GL_FRONT);
    Enable(GL_CULL_FACE);

    program = GL(CreateProgram)();
    GL(AttachShader)(program, shader(GL_VERTEX_SHADER, vertex_text));
    GL(AttachShader)(program, shader(GL_FRAGMENT_SHADER, fragment_text));
    GL(LinkProgram)(program);
    tint = GL(GetUniformLocation)(program, "tint");
    place = GL(GetUniformLocation)(program, "place");
    CHECK(tint >= 0 && place >= 0 && GL(GetError)() == GL_NO_ERROR);
}

/* DRAWS of KIND: two frames of them, then the counted ones in the middle of a third, which become
 * HARDWARE draws. COUNTED is a multiple of every cycle above and of the calls the driver collects.
 * Callgrind writes a dump named KIND. */
static void price(const char *kind, void (*draws)(unsigned), unsigned hardware)
{
    enum { COUNTED = 256, BEFORE = 32 };
    title = kind;
    for (unsigned frame = 0; frame < 2; frame++) {
        draws(COUNTED);
        GL(Flush)();
    }
    draws(BEFORE);
    CHECK(GL(GetError)() == GL_NO_ERROR);
    drawn = 0;
    CALLGRIND_START_INSTRUMENTATION;
    draws(COUNTED);
    CALLGRIND_STOP_INSTRUMENTATION;
    CALLGRIND_DUMP_STATS_AT(kind);
    CHECK(drawn == hardware && !skipped && GL(GetError)() == GL_NO_ERROR);
    GL(Finish)();
}

int main(void)
{
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_frontend_screen frontend = {
        .screen = poulsback_drm_screen_create(captable_device(), NULL)};
    CHECK(frontend.screen);
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    setup();
    price("plain", price_plain, 256);
    GL(BindBuffer)(GL_ELEMENT_ARRAY_BUFFER, 0);
    price("joined", price_joined, 8);
    price("pointruns", price_points, 8);
    Enable(GL_POINT_SMOOTH);
    price("smoothruns", price_points, 256);
    Disable(GL_POINT_SMOOTH);
    price("texture", price_texture, 256);
    GL(UseProgram)(program);
    price("uniform", price_uniform, 256);
    GL(UseProgram)(0);
    price("begin", price_begin, 256);
    GL(BindBuffer)(GL_ARRAY_BUFFER, 0);
    GL(ColorPointer)(4, GL_UNSIGNED_BYTE, sizeof(struct vertex), vertices[0].colour);
    price("arrays", price_arrays, 256);
    CHECK(st_api_make_current(NULL, NULL, NULL));
    st_destroy_context(st);
    st_screen_destroy(&frontend);
    frontend.screen->destroy(frontend.screen);
    printf("poulsback-draw-price: PASS\n");
    return 0;
}

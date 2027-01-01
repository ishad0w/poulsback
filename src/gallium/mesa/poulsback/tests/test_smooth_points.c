// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* GL_POINT_SMOOTH and GL_LINE_SMOOTH (docs/internals/mesa/draw-state.md#smooth-points) through a real
 * GL context of the locked Mesa on the product's screen, over the capability table's kernel
 * (test_captable_kernel.c), which runs no job.
 *
 * A smooth point is a sprite by the variant with the edge, with blending and without, whatever its
 * size and by the distance. A point with GL_POINT_SPRITE, an aliased one, one after a smooth one and
 * other primitives have the program alone. A program without such a form draws squares and skips
 * nothing. A smooth line has the asked width; the outlines and points of a polygon stay as wide as
 * they were asked. The ranges are the aliased ones.
 *
 * usage: poulsback-smooth-points */
#include "test_captable.h"
#include "poulsback_context_private.h"
#include "poulsback_metrics.h"
#include "poulsback_nir.h"
#include "poulsback_public.h"
#include "sgx535_fs_nir.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: %s: CHECK failed: %s\n", __FILE__, __LINE__, title, #x);       \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static const char *title = "setup";
#include "test_gl_context.h"

static unsigned skipped, draws, object, width;
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    skipped++;
    __real_poulsback_metrics_skipped(what, why);
}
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
    draws++;
    object = g->fragment->isp[0] >> 15 & 15u, width = (g->fragment->isp[0] >> 28) + 1u;
    return __real_poulsback_ws_render_draw_gpu(r, shape, g);
}

/* the programs made: clones of a NIR and compiles */
static unsigned clones, compiles;
nir_shader *__real_nir_shader_clone(void *, const nir_shader *);
nir_shader *__wrap_nir_shader_clone(void *, const nir_shader *);
nir_shader *__wrap_nir_shader_clone(void *owner, const nir_shader *s)
{
    clones++;
    return __real_nir_shader_clone(owner, s);
}
__typeof__(sgx535_fs_from_nir_reserved) __real_sgx535_fs_from_nir_reserved,
    __wrap_sgx535_fs_from_nir_reserved;
enum sgx535_fs_status __wrap_sgx535_fs_from_nir_reserved(uint8_t core, const nir_shader *s,
                                                         uint32_t reserved,
                                                         struct sgx535_fs_nir *out)
{
    compiles++;
    return __real_sgx535_fs_from_nir_reserved(core, s, reserved, out);
}
/* no vertex program for a point one pixel larger, while set */
static bool no_larger;
__typeof__(poulsback_vertex_shader_program_biased) __real_poulsback_vertex_shader_program_biased,
    __wrap_poulsback_vertex_shader_program_biased;
const struct poulsback_frame_gpu_program *__wrap_poulsback_vertex_shader_program_biased(
    struct poulsback_vertex_shader *v, const uint8_t components[SGX535_VERTEX_INPUTS],
    const struct sgx535_vertex_tc *tc, uint32_t n, uint8_t planes,
    const struct sgx535_vertex_sampler forms[SGX535_VERTEX_SAMPLERS],
    const struct poulsback_vertex_bias *bias)
{
    if (no_larger && n && tc[n - 1].location & SGX535_VERTEX_LARGER)
        return NULL;
    return __real_poulsback_vertex_shader_program_biased(v, components, tc, n, planes, forms, bias);
}

static const struct poulsback_context *driver;
static void draw(const char *what, GLenum mode)
{
    title = what;
    skipped = draws = 0;
    GL(DrawArrays)(mode, 0, 3);
    GL(Flush)();
    CHECK(GL(GetError)() == GL_NO_ERROR && !skipped && draws == 1);
}
/* A call of MODE is a draw of the ISP object WANT. */
static void expect(const char *what, GLenum mode, unsigned want)
{
    draw(what, mode);
    CHECK(object == want);
}
/* One of points is a draw of sprites by the program with the edge. */
static void smooth(const char *what)
{
    draw(what, GL_POINTS);
    CHECK((object == SGX535_ISP_SPRITE01UV || object == SGX535_ISP_SPRITE10UV) &&
          driver->bound[FS]->u.fs.sprite &&
          driver->bound[FS]->u.fs.sprite_mask == POULSBACK_SMOOTH_POINT);
}
static void attach(GLuint program, GLenum stage, const char *source)
{
    const GLuint shader = GL(CreateShader)(stage);
    GL(ShaderSource)(shader, 1, &source, NULL);
    GL(CompileShader)(shader);
    GL(AttachShader)(program, shader);
}
/* The program of the fragment shader SOURCE and of VERTEX, or without one the fixed function. */
static GLuint use_both(const char *vertex, const char *source)
{
    const GLuint program = GL(CreateProgram)();
    GLint linked = 0;
    if (vertex)
        attach(program, GL_VERTEX_SHADER, vertex);
    attach(program, GL_FRAGMENT_SHADER, source);
    GL(LinkProgram)(program);
    GL(GetProgramiv)(program, GL_LINK_STATUS, &linked);
    CHECK(linked);
    GL(UseProgram)(program);
    return program;
}
static GLuint use(const char *source)
{
    return use_both(NULL, source);
}

/* A fragment program with N values that are all live at once, in the caller's memory. */
static char *with_live(unsigned n)
{
    char *text = NULL;
    size_t bytes;
    FILE *out = open_memstream(&text, &bytes);
    CHECK(out);
    fprintf(out, "void main() {\n    float v0 = gl_FragCoord.x * 0.01;\n");
    for (unsigned k = 1; k < n; k++)
        fprintf(out, "    float v%u = v%u * v%u + 0.5;\n", k, k - 1, k - 1);
    fprintf(out, "    float sum = v%u;\n", n - 1);
    for (unsigned k = n - 1; k-- > 0;)
        fprintf(out, "    sum += v%u;\n", k);
    fprintf(out, "    gl_FragColor = vec4(sum);\n}\n");
    CHECK(!fclose(out) && text);
    return text;
}
/* A fragment program with N values that are all live at once, of varyings and uniforms, in the
 * caller's memory: it runs short of constants before it does of temporaries. */
static char *with_constants(unsigned n)
{
    char *text = NULL;
    size_t bytes;
    FILE *out = open_memstream(&text, &bytes);
    CHECK(out);
    fprintf(out, "varying vec4 a, b;\nuniform vec4 u[8];\nvoid main() {\n    float c = a.x;\n");
    for (unsigned k = 0; k < n; k++)
        fprintf(out, "    float v%u = sin(a.%c * %u.3 + b.%c * u[%u].%c);\n", k, "xyzw"[k % 4],
                k + 1, "yzwx"[k / 4 % 4], k % 8, "xyzw"[k / 8 % 4]);
    for (unsigned k = 0; k < 2 * n; k++)
        fprintf(out, "    c = c * v%u + u[%u].w;\n", k < n ? k : 2 * n - 1 - k, k % n % 8);
    fprintf(out, "    gl_FragColor = vec4(c);\n}\n");
    CHECK(!fclose(out) && text);
    return text;
}

int main(void)
{
    static const float vertex[3][3] = {{0, 0, 0}, {0.5f, 0, 0}, {0, 0.5f, 0}};
    struct pipe_frontend_screen frontend = {0};
    float range[2];
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    frontend.screen = screen;
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    gl_target(64);
    driver = (const struct poulsback_context *)st->pipe;
    GL(Clear)(GL_COLOR_BUFFER_BIT);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(VertexPointer)(3, GL_FLOAT, 0, vertex);
    title = "the ranges";
    GL(GetFloatv)(GL_SMOOTH_POINT_SIZE_RANGE, range);
    CHECK(range[0] == 1.0f && range[1] == 16.0f);
    GL(GetFloatv)(GL_SMOOTH_LINE_WIDTH_RANGE, range);
    CHECK(range[0] == 1.0f && range[1] == 16.0f);

    expect("an aliased point", GL_POINTS, SGX535_ISP_SPRITES);
    CHECK(!driver->bound[FS]->u.fs.sprite);
    GL(Enable)(GL_POINT_SMOOTH);
    smooth("a smooth point of size 1");
    GL(PointSize)(5.0f);
    smooth("of size 5");
    GL(Enable)(GL_BLEND);
    GL(BlendFunc)(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    smooth("with blending");
    GL(PointParameterfv)(GL_POINT_DISTANCE_ATTENUATION, (const float[]){1, 0.5f, 0});
    smooth("smaller with the distance");
    GL(PointParameterfv)(GL_POINT_DISTANCE_ATTENUATION, (const float[]){1, 0, 0});
    expect("a triangle", GL_TRIANGLES, SGX535_ISP_TRIANGLES);
    GL(Enable)(GL_POINT_SPRITE);
    expect("a sprite is not smooth", GL_POINTS, SGX535_ISP_SPRITES);
    GL(Disable)(GL_POINT_SPRITE);
    GL(PointSize)(4.0f);
    GL(PolygonMode)(GL_FRONT_AND_BACK, GL_POINT);
    expect("a polygon's points", GL_TRIANGLES, SGX535_ISP_POINTTRI);
    CHECK(width == 4);
    GL(PolygonMode)(GL_FRONT_AND_BACK, GL_FILL);

    /* a derivative beside a loop that each pixel leaves by itself has no form */
    use("void main() {\n"
        "    vec4 c = gl_FragCoord * 0.01;\n"
        "    for (int i = 0; i < 200; i++) {\n"
        "        c = fract(c * 1.7 + c.yzwx);\n"
        "        if (c.x > 0.9) break;\n"
        "    }\n"
        "    gl_FragColor = c;\n"
        "}\n");
    for (unsigned again = 0; again < 2; again++) {
        expect("a program without a smooth form", GL_POINTS, SGX535_ISP_SPRITES);
        CHECK(!driver->bound[FS]->u.fs.sprite && !driver->bound[FS]->u.fs.refused);
        CHECK(driver->bound[RASTER]->u.raster.point_smooth);
    }
    /* nor has one that draws by its uniforms' values alone */
    const GLuint valued = use("uniform int value;\n"
                              "void main() {\n"
                              "    float sum = 0.0;\n"
                              "    for (int i = 0; i < value; i++) {\n"
                              "        if (gl_FragCoord.x < float(i)) break;\n"
                              "        sum += fwidth(gl_FragCoord.y * float(i));\n"
                              "    }\n"
                              "    gl_FragColor = vec4(sum);\n"
                              "}\n");
    GL(Uniform1i)(GL(GetUniformLocation)(valued, "value"), 4);
    expect("a program drawn by its uniforms' values", GL_POINTS, SGX535_ISP_SPRITES);
    CHECK(driver->bound[FS]->u.fs.refused);
    /* nor one whose variant is out of temporaries, which only the draw's link finds: the program
     * with the most live values that draws at all */
    unsigned live = 260;
    GL(Disable)(GL_POINT_SMOOTH);
    do {
        char *source = with_live(--live);
        use(source);
        free(source);
        skipped = 0;
        GL(DrawArrays)(GL_POINTS, 0, 3);
        GL(Flush)();
    } while (skipped);
    CHECK(live > 64 && live < 259);
    GL(Enable)(GL_POINT_SMOOTH);
    for (unsigned again = 0; again < 2; again++) {
        expect("a program with many live values", GL_POINTS, SGX535_ISP_SPRITES);
        CHECK(driver->bound[FS]->u.fs.sprite && driver->bound[RASTER]->u.raster.point_smooth);
    }
    /* the same after tries with more constants: once these are made, a draw makes none */
    char *constants = with_constants(106);
    use_both("varying vec4 a, b;\n"
             "void main() {\n"
             "    gl_Position = gl_Vertex;\n"
             "    a = gl_Vertex;\n"
             "    b = gl_Vertex.yxzw;\n"
             "}\n",
             constants);
    free(constants);
    for (unsigned again = 0; again < 10; again++) {
        clones = compiles = 0;
        expect("a program out of constants, then of temporaries", GL_POINTS, SGX535_ISP_SPRITES);
        CHECK(driver->bound[FS]->u.fs.room[ROOM_SPRITE].tries);
        CHECK(again ? again < 9 || (!clones && !compiles) : clones && compiles);
    }
    GL(UseProgram)(0);
    smooth("smooth again");
    /* a refusal before the first operation does not look at what the call before it drew */
    char *source = with_live(live + 1); /* skipped above */
    const GLuint refused = use(source);
    free(source);
    for (unsigned skip = 0; skip < 2; skip++) {
        title = "a call before the vertex stage's refusal";
        GL(Disable)(GL_POINT_SMOOTH);
        GL(UseProgram)(skip ? refused : 0);
        skipped = 0;
        GL(DrawArrays)(GL_POINTS, 0, 3);
        GL(Flush)();
        CHECK(skipped == skip);
        GL(UseProgram)(0);
        GL(Enable)(GL_POINT_SMOOTH);
        no_larger = true;
        expect(skip ? "no larger point after a skipped call" : "no larger point after a drawn call",
               GL_POINTS, SGX535_ISP_SPRITES);
        no_larger = false;
    }
    smooth("a larger point again");
    GL(Disable)(GL_POINT_SMOOTH);
    expect("an aliased point again", GL_POINTS, SGX535_ISP_SPRITES);

    GL(Enable)(GL_LINE_SMOOTH);
    GL(LineWidth)(5.0f);
    expect("a smooth line", GL_LINES, SGX535_ISP_LINES);
    CHECK(width == 5);
    GL(LineWidth)(40.0f);
    expect("a line of the greatest width", GL_LINES, SGX535_ISP_LINES);
    CHECK(width == 16);
    st_destroy_context(st);
    st_screen_destroy(&frontend);
    screen->destroy(screen);
    title = "the end";
    CHECK(!captable_held());
    puts("poulsback-smooth-points: ok");
    return 0;
}

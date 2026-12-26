// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Program objects through a real GL context of the locked Mesa on the product's screen, over the
 * capability table's kernel (test_captable_kernel.c): one ARB vertex program loaded more than once,
 * and a GLSL program that asks for transform feedback.
 *
 * st/mesa keeps a copy of the program for the draws it does itself, glRasterPos among them. A load
 * must replace that copy: freed and kept, it is freed again by the next load, the object's deletion
 * or the context's end, and glRasterPos reads it. Each case runs in a process of its own, so one
 * that aborts does not hide the next. Reading freed memory need not crash, so the raster case
 * compares the position with the last program's: each text puts the vertex elsewhere, two of them by
 * a constant, so that an old text and an old constant both show.
 *
 * The driver has no transform feedback and refuses the shader of a program that asks for it. That
 * case checks how a refused program is reported today: GL takes and links the program, the driver
 * frees its shader, draws nothing of it and stops the context, and the next read answers
 * GL_OUT_OF_MEMORY. Wanted is GL_INVALID_OPERATION from glTransformFeedbackVaryings, as the
 * extension is not offered: the program then links without it and the context goes on.
 *
 * usage: poulsback-program-reload */
#include "test_captable.h"
#include "poulsback_public.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/ralloc.h"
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

enum { SIZE = 64 };
enum then { END, DELETE, RASTER };
static void run(unsigned loads, enum then then)
{
    static const char *const programs[] = {
        "!!ARBvp1.0\nADD result.position, vertex.position, {0.25, 0, 0, 0};\nEND\n",
        "!!ARBvp1.0\nADD result.position, vertex.position.yxzw, {0, 0.25, 0, 0};\nEND\n",
        "!!ARBvp1.0\nMOV result.position, -vertex.position;\nMOV result.position.zw, "
        "vertex.position;\nEND\n",
    };
    /* where each of them puts the vertex (0.5, 0) */
    static const float window[][2] = {{56, 32}, {32, 56}, {16, 32}};
    static struct pipe_frontend_screen frontend;
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen && loads && loads <= ARRAY_SIZE(programs));
    frontend.screen = screen;
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    gl_target(SIZE);
    GLuint program;
    GL(GenProgramsARB)(1, &program);
    GL(BindProgramARB)(GL_VERTEX_PROGRAM_ARB, program);
    GL(Enable)(GL_VERTEX_PROGRAM_ARB);
    for (unsigned i = 0; i < loads; i++) {
        GL(ProgramStringARB)(GL_VERTEX_PROGRAM_ARB, GL_PROGRAM_FORMAT_ASCII_ARB,
                             (GLsizei)strlen(programs[i]), programs[i]);
        CHECK(GL(GetError)() == GL_NO_ERROR);
    }
    if (then == RASTER) {
        float position[4];
        GL(RasterPos2f)(0.5f, 0);
        GL(GetFloatv)(GL_CURRENT_RASTER_POSITION, position);
        CHECK(position[0] == window[loads - 1][0] && position[1] == window[loads - 1][1]);
    }
    if (then == DELETE) {
        GL(BindProgramARB)(GL_VERTEX_PROGRAM_ARB, 0);
        GL(DeleteProgramsARB)(1, &program);
    }
    CHECK(GL(GetError)() == GL_NO_ERROR);
    if (then != END)
        puts("  before the context's end");
    st_destroy_context(st);
    screen->destroy(screen);
    CHECK(!captable_held());
}

/* The vertex shaders with transform feedback that Mesa handed to the driver, and those of them that
 * the driver had freed when it answered. */
static unsigned refused, freed;
static void *(*create_vs)(struct pipe_context *, const struct pipe_shader_state *);
static void shader_freed(void *shader)
{
    (void)shader;
    freed++;
}
static void *watched_create_vs(struct pipe_context *p, const struct pipe_shader_state *s)
{
    if (!s->stream_output.num_outputs)
        return create_vs(p, s);
    CHECK(s->type == PIPE_SHADER_IR_NIR);
    ralloc_set_destructor(s->ir.nir, shader_freed);
    void *made = create_vs(p, s);
    refused += !made;
    CHECK(made || freed == refused);
    return made;
}
/* A linked program that asks for CAPTURED, if any, as its transform feedback. */
static GLuint glsl_program(const char *captured)
{
    static const char *const text[] = {
        "varying vec4 colour;\n"
        "void main() { gl_Position = gl_Vertex; colour = gl_Color; }\n",
        "varying vec4 colour;\nvoid main() { gl_FragColor = colour; }\n"};
    const GLuint program = GL(CreateProgram)();
    for (unsigned k = 0; k < 2; k++) {
        const GLuint shader = GL(CreateShader)(k ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        GL(ShaderSource)(shader, 1, &text[k], NULL);
        GL(CompileShader)(shader);
        GL(AttachShader)(program, shader);
        GL(DeleteShader)(shader);
    }
    CHECK(GL(GetError)() == GL_NO_ERROR);
    if (captured)
        GL(TransformFeedbackVaryings)(program, 1, &captured, GL_INTERLEAVED_ATTRIBS);
    GL(LinkProgram)(program);
    GLint linked;
    GL(GetProgramiv)(program, GL_LINK_STATUS, &linked);
    CHECK(linked && GL(GetError)() == GL_NO_ERROR);
    return program;
}
/* The jobs of a rectangle drawn with PROGRAM. */
static unsigned drawn(GLuint program)
{
    const unsigned before = captable_kernel.submits;
    GL(UseProgram)(program);
    GL(Rectf)(-1, -1, 1, 1);
    GL(Finish)();
    return captable_kernel.submits - before;
}
static void capture(void)
{
    static struct pipe_frontend_screen frontend;
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    frontend.screen = screen;
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    gl_target(SIZE);
    create_vs = st->pipe->create_vs_state;
    st->pipe->create_vs_state = watched_create_vs;
    uint32_t pixel;
    const GLuint plain = glsl_program(NULL);
    CHECK(drawn(plain) && !refused);
    GL(ReadPixels)(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &pixel);
    CHECK(GL(GetError)() == GL_NO_ERROR);
    const GLuint captured = glsl_program("colour");
    CHECK(!drawn(captured) && refused);
    GL(ReadPixels)(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &pixel);
    CHECK(GL(GetError)() == GL_OUT_OF_MEMORY);
    GL(UseProgram)(0);
    GL(DeleteProgram)(captured);
    GL(DeleteProgram)(plain);
    st_destroy_context(st);
    screen->destroy(screen);
    CHECK(!captable_held());
}

/* A case in a process of its own, LOADS of the ARB program or, with 0, the capture: 1 if it
 * failed. */
static unsigned failed_case(unsigned loads, enum then then, const char *name)
{
    int status;
    const pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        if (loads)
            run(loads, then);
        else
            capture();
        exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child);
    printf("%s: %u loads, then %s (status %#x)\n", status ? "FAILED" : "ok", loads, name,
           (unsigned)status);
    return status != 0;
}

int main(void)
{
    static const char *const names[] = {"the context's end", "a delete", "a raster position"};
    unsigned failed = 0;
    setvbuf(stdout, NULL, _IOLBF, 0); /* a case that aborts leaves the lines before it */
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    for (unsigned loads = 1; loads <= 3; loads++)
        for (enum then then = END; then <= RASTER; then++)
            failed += failed_case(loads, then, names[then]);
    failed += failed_case(0, END, "a program with transform feedback");
    return failed != 0;
}

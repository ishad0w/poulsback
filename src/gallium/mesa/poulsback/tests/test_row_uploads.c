// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Who may replace the buffer of the context's stream_uploader, through a real GL context of the
 * locked Mesa on the product's screen, over the capability table's kernel
 * (test_captable_kernel.c).
 *
 * u_upload_alloc gives a buffer without a reference: it lives while the uploader has it, and who
 * makes the uploader take another keeps the old one for as long as it is in use. st/mesa puts a
 * constant attribute there and passes the buffer to set_vertex_buffers only after other hooks, each
 * of which may draw the open draw. So a draw's own rows must leave that buffer where it is. Each
 * case leaves less room in it than the rows of its draw take.
 *
 * The rows' own uploader keeps its buffer in turn, so rows larger than that buffer do not go
 * through it, also where the kernel refuses them a buffer of their own.
 *
 * usage: poulsback-row-uploads */
#include "test_captable.h"
#include "poulsback_context_private.h"
#include "poulsback_public.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/u_upload_mgr.h"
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
static unsigned failed;
#include "test_gl_context.h"

/* the driver's own uploads of rows, and the largest one's bytes */
static unsigned row_uploads, largest;
void __real_u_upload_alloc_ref(struct u_upload_mgr *, unsigned, unsigned, unsigned, unsigned *,
                               struct pipe_resource **, void **);
void __wrap_u_upload_alloc_ref(struct u_upload_mgr *, unsigned, unsigned, unsigned, unsigned *,
                               struct pipe_resource **, void **);
void __wrap_u_upload_alloc_ref(struct u_upload_mgr *u, unsigned low, unsigned size, unsigned align,
                               unsigned *offset, struct pipe_resource **out, void **map)
{
    row_uploads++, largest = MAX2(largest, size);
    __real_u_upload_alloc_ref(u, low, size, align, offset, out, map);
}

/* The buffer that U allocates BYTES from, and what is left in it after them. */
static struct pipe_resource *take(struct u_upload_mgr *u, unsigned bytes, unsigned *left)
{
    struct pipe_resource *buffer = NULL, *release = NULL;
    unsigned offset;
    void *map;
    u_upload_alloc(u, 0, bytes, 16, &offset, &buffer, &release, &map);
    CHECK(buffer && map);
    pipe_resource_reference(&release, NULL);
    u_upload_unmap(u);
    *left = buffer->width0 - offset - bytes;
    return buffer;
}

/* A vertex's row is 32 bytes. */
enum { SIZE = 64, VERTICES = 96, LARGE = 33000, ROOM = 512 };
static const float position[LARGE][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
static unsigned char colour[LARGE][4];
static unsigned short list[LARGE];
static void draw(void)
{
    GL(DrawElements)(GL_TRIANGLES, VERTICES, GL_UNSIGNED_SHORT, list);
}

/* A program that reads the attributes: under fixed function a constant one is a uniform. */
static const char program[] = "!!ARBvp1.0\nMOV result.position, vertex.position;\n"
                              "MOV result.color, vertex.color;\nEND\n";

/* What comes after the draw and draws it. */
static void constant_attribute(void) /* the colour is the one set before the first draw */
{
    GL(DisableClientState)(GL_COLOR_ARRAY);
    draw();
}
static void other_blend(void)
{
    GL(Enable)(GL_BLEND);
    draw();
}
static void other_viewport(void)
{
    GL(Viewport)(1, 1, SIZE / 2, SIZE / 2);
    draw();
}
static void other_program(void)
{
    GL(Disable)(GL_VERTEX_PROGRAM_ARB);
    draw();
}
static void clear(void)
{
    GL(Clear)(GL_COLOR_BUFFER_BIT);
}
static void end_of_frame(void)
{
    GL(Flush)();
}
/* its draw is not kept open: indices from a buffer */
static void drawn_at_once(void)
{
    GLuint buffer;
    GL(GenBuffers)(1, &buffer);
    GL(BindBuffer)(GL_ELEMENT_ARRAY_BUFFER, buffer);
    GL(BufferData)(GL_ELEMENT_ARRAY_BUFFER, VERTICES * sizeof(*list), list, GL_STATIC_DRAW);
    GL(DrawElements)(GL_TRIANGLES, VERTICES, GL_UNSIGNED_SHORT, NULL);
}
/* The kernel refuses its buffer REFUSED times: the draw asks again, then goes in smaller parts. */
static unsigned refused;
static void large(void)
{
    GL(Flush)();
    const unsigned submits = captable_kernel.submits;
    captable_refuse(LARGE * 32u, refused);
    GL(DrawElements)(GL_TRIANGLES, LARGE, GL_UNSIGNED_SHORT, list);
    captable_refuse(0, 0);
    GL(Flush)();
    CHECK(captable_kernel.submits != submits);
}

static struct pipe_frontend_screen frontend;
static void run(void (*next)(void))
{
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    gl_target(SIZE);
    GL(Clear)(GL_COLOR_BUFFER_BIT);
    GL(BindProgramARB)(GL_VERTEX_PROGRAM_ARB, 1);
    GL(ProgramStringARB)(GL_VERTEX_PROGRAM_ARB, GL_PROGRAM_FORMAT_ASCII_ARB, sizeof(program) - 1,
                         program);
    GL(Enable)(GL_VERTEX_PROGRAM_ARB);
    GL(Color4f)(1, 0, 1, 1);
    /* flat shading over colours that differ: each triangle's rows are gathered and uploaded */
    GL(ShadeModel)(GL_FLAT);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(VertexPointer)(3, GL_FLOAT, 0, position);
    GL(EnableClientState)(GL_COLOR_ARRAY);
    GL(ColorPointer)(4, GL_UNSIGNED_BYTE, 0, colour);

    struct u_upload_mgr *const uploader = st->pipe->stream_uploader;
    CHECK(uploader == st->pipe->const_uploader);
    unsigned left;
    (void)take(uploader, 16, &left);
    struct pipe_resource *const before = take(uploader, left - ROOM, &left);
    CHECK(left == ROOM);
    row_uploads = largest = 0;
    if (next != drawn_at_once && next != large)
        draw();
    next();
    GL(Flush)();
    CHECK((row_uploads || next == large) && largest <= POULSBACK_ROW_UPLOADER_BYTES);
    CHECK(GL(GetError)() == GL_NO_ERROR);
    const bool same = take(uploader, 16, &left) == before;
    printf("%s: %s\n", same ? "ok" : "FAILED, the buffer was replaced", title);
    failed += !same;
    st_destroy_context(st);
}

int main(void)
{
    static const struct {
        const char *title;
        void (*next)(void);
    } cases[] = {{"another blend state", other_blend},        {"another viewport", other_viewport},
                 {"another program", other_program},          {"a clear", clear},
                 {"the frame's end", end_of_frame},           {"a draw at once", drawn_at_once},
                 {"a constant attribute", constant_attribute}};
    setvbuf(stdout, NULL, _IOLBF, 0); /* a case that aborts leaves the lines before it */
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    for (unsigned i = 0; i < LARGE; i++)
        list[i] = (unsigned short)i, colour[i][i % 3] = 255, colour[i][3] = 255;
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    frontend.screen = screen;
    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        title = cases[i].title;
        run(cases[i].next);
    }
    title = "rows larger than a buffer";
    for (refused = 0; refused <= 8; refused++)
        run(large);
    screen->destroy(screen);
    title = "the end";
    CHECK(!captable_held());
    return failed != 0;
}

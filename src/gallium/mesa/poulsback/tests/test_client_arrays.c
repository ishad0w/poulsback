// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Indexed draws from client vertex arrays through a GL context of the locked Mesa on the product's
 * screen and context, over the capability table's kernel (test_captable_kernel.c): Mesa does not
 * scan the indices for a draw that the driver takes (patches/index-bounds.patch), the driver is
 * handed the application's own range and draws, and Mesa's feedback, which reads the bounds, still
 * scans. A draw without a program takes the vertices of generic attribute 0 from the client's
 * memory too (patches/generic0-client-array.patch).
 *
 * usage: poulsback-client-arrays */
#include "test_captable.h"
#include "poulsback_metrics.h"
#include "poulsback_public.h"
#include "frontend/api.h"
#define GL_GLEXT_PROTOTYPES
#include "util/glheader.h"
#include "main/mtypes.h"
#include "glapi/glapi/glapi.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "state_tracker/st_context.h"
#include "vbo/vbo.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            _exit(1);                                                                              \
        }                                                                                          \
    } while (0)
#define GL(name) ((__typeof__(&gl##name))_mesa_glapi_get_proc_address("gl" #name))

/* ---- what Mesa scans and what the driver is handed ---- */
static unsigned scans, draws, skips;
static struct pipe_draw_info last;
bool __real_vbo_get_minmax_indices_gallium(struct gl_context *, struct pipe_draw_info *,
                                           const struct pipe_draw_start_count_bias *, unsigned);
bool __wrap_vbo_get_minmax_indices_gallium(struct gl_context *, struct pipe_draw_info *,
                                           const struct pipe_draw_start_count_bias *, unsigned);
bool __wrap_vbo_get_minmax_indices_gallium(struct gl_context *ctx, struct pipe_draw_info *info,
                                           const struct pipe_draw_start_count_bias *draw,
                                           unsigned n)
{
    scans++;
    return __real_vbo_get_minmax_indices_gallium(ctx, info, draw, n);
}
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    (void)what;
    fprintf(stderr, "skipped: %s\n", why ? why : "");
    skips++;
}
static pipe_draw_func real_draw;
static void spy_draw(struct pipe_context *p, const struct pipe_draw_info *info, unsigned drawid,
                     const struct pipe_draw_indirect_info *indirect,
                     const struct pipe_draw_start_count_bias *draw, unsigned n)
{
    draws++;
    last = *info;
    real_draw(p, info, drawid, indirect, draw, n);
}

static struct pipe_vertex_buffer first;
static __typeof__(((struct pipe_context *)0)->set_vertex_buffers) real_buffers;
static void spy_buffers(struct pipe_context *p, unsigned n, const struct pipe_vertex_buffer *vb)
{
    first = n ? vb[0] : (struct pipe_vertex_buffer){0};
    real_buffers(p, n, vb);
}

int main(void)
{
    const int fd = captable_device();
    CHECK(fd >= 0);
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_frontend_screen frontend = {.screen = poulsback_drm_screen_create(fd, NULL)};
    CHECK(frontend.screen && frontend.screen->caps.ignores_index_bounds);
    const struct st_context_attribs attribs = {.profile = API_OPENGL_COMPAT};
    enum st_context_error error;
    struct st_context *st = st_api_create_context(&frontend, &attribs, &error, NULL);
    CHECK(st && st_api_make_current(st, NULL, NULL));
    real_draw = st->pipe->draw_vbo;
    st->pipe->draw_vbo = spy_draw;
    real_buffers = st->pipe->set_vertex_buffers;
    st->pipe->set_vertex_buffers = spy_buffers;

    GLuint texture, framebuffer;
    GL(GenTextures)(1, &texture);
    GL(BindTexture)(GL_TEXTURE_2D, texture);
    GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    GL(GenFramebuffers)(1, &framebuffer);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer);
    GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    CHECK(GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    GL(BindTexture)(GL_TEXTURE_2D, 0);
    GL(Viewport)(0, 0, 64, 64);

    static const GLfloat rows[6][4] = {{-1, -1, 0, 1}, {1, -1, 0, 1}, {-1, 1, 0, 1},
                                       {1, 1, 0, 1},   {0, 0, 0, 1},  {0, 1, 0, 1}};
    static const GLubyte bytes[3] = {1, 2, 3};
    static const GLushort shorts[3] = {1, 2, 3};
    static const GLuint words[3] = {1, 2, 3};
    static const struct {
        GLenum type;
        const void *indices;
    } sizes[3] = {{GL_UNSIGNED_BYTE, bytes}, {GL_UNSIGNED_SHORT, shorts}, {GL_UNSIGNED_INT, words}};
    GL(VertexPointer)(4, GL_FLOAT, 0, rows);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    for (unsigned k = 0; k < 3; k++) {
        draws = 0;
        GL(DrawElements)(GL_TRIANGLES, 3, sizes[k].type, sizes[k].indices);
        CHECK(draws == 1 && last.has_user_indices && last.index_size == 1u << k &&
              !last.index_bounds_valid);
        /* a range that is wrong comes as a valid one: only the driver's own scan is to be trusted */
        GL(DrawRangeElements)(GL_TRIANGLES, 0, 1, 3, sizes[k].type, sizes[k].indices);
        CHECK(draws == 2 && last.index_bounds_valid && last.min_index == 0 && last.max_index == 1);
    }
    /* several lists, one of them empty; then nothing but empty ones */
    static const GLsizei counts[3] = {3, 0, 3}, none[3] = {0};
    const void *const lists[3] = {shorts, shorts, shorts};
    GL(MultiDrawElements)(GL_TRIANGLES, counts, GL_UNSIGNED_SHORT, lists, 3);
    GL(MultiDrawElements)(GL_TRIANGLES, none, GL_UNSIGNED_SHORT, lists, 3);
    GL(Finish)();
    CHECK(GL(GetError)() == GL_NO_ERROR && !scans && !skips);

    /* feedback is Mesa's own drawing, from the vertices the bounds name */
    GLfloat values[64] = {0};
    GL(FeedbackBuffer)(64, GL_2D, values);
    GL(RenderMode)(GL_FEEDBACK);
    draws = 0;
    GL(DrawElements)(GL_TRIANGLES, 3, GL_UNSIGNED_SHORT, shorts);
    CHECK(GL(RenderMode)(GL_RENDER) == 8 && scans == 1 && !draws);
    CHECK(values[0] == (GLfloat)GL_POLYGON_TOKEN && values[1] == 3.0f);
    float x = 0, y = 0;
    for (unsigned v = 0; v < 3; v++)
        x += values[2 + 2 * v], y += values[3 + 2 * v];
    CHECK(x == 128.0f && y == 128.0f); /* the corners (64, 0), (0, 64) and (64, 64) */
    CHECK(GL(GetError)() == GL_NO_ERROR);

    /* generic attribute 0 is the position: in the client's memory, then in a buffer, then there
     * beside a colour in the client's memory */
    GLuint buffer;
    GL(DisableClientState)(GL_VERTEX_ARRAY);
    GL(EnableVertexAttribArray)(0);
    GL(GenBuffers)(1, &buffer);
    for (unsigned k = 0; k < 3; k++) {
        if (k == 2) {
            GL(BindBuffer)(GL_ARRAY_BUFFER, 0);
            GL(ColorPointer)(4, GL_FLOAT, 0, rows);
            GL(EnableClientState)(GL_COLOR_ARRAY);
        }
        GL(BindBuffer)(GL_ARRAY_BUFFER, k ? buffer : 0);
        if (k == 1)
            GL(BufferData)(GL_ARRAY_BUFFER, sizeof(rows), rows, GL_STATIC_DRAW);
        /* not the address of the draws before: Mesa hands the same buffers on only once */
        GL(VertexAttribPointer)(0, 4, GL_FLOAT, GL_FALSE, 0, k ? NULL : rows[1]);
        draws = 0;
        first = (struct pipe_vertex_buffer){0};
        GL(DrawArrays)(GL_TRIANGLES, 0, 3);
        CHECK(draws == 1 && first.is_user_buffer == !k);
        CHECK(k ? first.buffer.resource != NULL : first.buffer.user == rows[1]);
        GL(Finish)();
        CHECK(GL(GetError)() == GL_NO_ERROR && !skips);
    }

    CHECK(st_api_make_current(NULL, NULL, NULL));
    st_destroy_context(st);
    st_screen_destroy(&frontend);
    frontend.screen->destroy(frontend.screen);
    printf("poulsback-client-arrays: PASS\n");
    return 0;
}

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A GL context of the locked Mesa without a window, for the fixtures that drive the driver through
 * GL (test_bitmaps.c, test_buffer_writes.c, test_disk_cache.c, test_draw_price.c, test_es2.c,
 * test_extensions.c, test_flat_colours.c, test_framebuffer_formats.c, test_front_and_back.c, which
 * adds a window, test_gpu_core.c, test_half_floats.c, test_kept_draws.c, test_line_stipple.c,
 * test_lit.c, test_program_reload.c, test_row_uploads.c, test_smooth_points.c, test_swap_depth.c, which adds windows,
 * test_texture_memory.c, test_texture_uploads.c, test_uniform_variants.c and
 * test_viewport_range.c). The includer defines CHECK first. */
#ifndef POULSBACK_TEST_GL_CONTEXT_H
#define POULSBACK_TEST_GL_CONTEXT_H
#include "frontend/api.h"
#define GL_GLEXT_PROTOTYPES
#include "util/glheader.h"
#include "glapi/glapi/glapi.h"
#include "state_tracker/st_context.h"
#include <stddef.h>

#define GL(name) ((__typeof__(&gl##name))_mesa_glapi_get_proc_address("gl" #name))

/* A context made current, in the share group of SHARE. */
static struct st_context *gl_context_current(struct pipe_frontend_screen *frontend, gl_api api,
                                             struct st_context *share)
{
    const struct st_context_attribs attribs = {.profile = api};
    enum st_context_error error;
    struct st_context *st = st_api_create_context(frontend, &attribs, &error, share);
    CHECK(st && st_api_make_current(st, NULL, NULL));
    return st;
}
/* A SIZE x SIZE texture framebuffer, bound, with its viewport; no texture stays bound. */
static void gl_target(GLsizei size)
{
    GLuint texture, framebuffer;
    GL(GenTextures)(1, &texture);
    GL(BindTexture)(GL_TEXTURE_2D, texture);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    GL(GenFramebuffers)(1, &framebuffer);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer);
    GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    CHECK(GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    GL(BindTexture)(GL_TEXTURE_2D, 0);
    GL(Viewport)(0, 0, size, size);
}
static inline void gl_link(GLuint program)
{
    GLint linked = 0;
    GL(LinkProgram)(program);
    GL(GetProgramiv)(program, GL_LINK_STATUS, &linked);
    CHECK(linked);
}
/* A linked program of the two stages' GLSL texts, NULL for a stage of the fixed function's. */
static inline GLuint gl_program(const char *vertex, const char *fragment)
{
    const char *const text[] = {vertex, fragment};
    const GLuint program = GL(CreateProgram)();
    for (unsigned k = 0; k < 2; k++) {
        if (!text[k])
            continue;
        const GLuint shader = GL(CreateShader)(k ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        GL(ShaderSource)(shader, 1, &text[k], NULL);
        GL(CompileShader)(shader);
        GL(AttachShader)(program, shader);
        GL(DeleteShader)(shader);
    }
    gl_link(program);
    return program;
}

#endif

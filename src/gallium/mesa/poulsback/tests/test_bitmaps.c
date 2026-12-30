// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* glBitmap, whose bitmaps Mesa may hold and draw together later, through a GL context of the locked
 * Mesa on the product's screen, over the capability table's kernel (test_captable_kernel.c): each
 * is drawn with the state of its time and in its turn, and those that no change of state parts
 * share a draw (patches/bitmap-hold.patch); one without memory is an error of GL
 * (patches/bitmap-no-memory.patch).
 *
 * usage: poulsback-bitmaps */
#include "test_captable.h"
#include "poulsback_public.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: %s: CHECK failed: %s\n", __FILE__, __LINE__, title, #x);       \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static const char *title = "setup";
#include "test_gl_context.h"

/* ---- the draws, each as the widths of the textures it reads and its fragment constants, and the
 * refusals ---- */
enum { HELD = 512, UNITS = 2, DRAWS = 4, CONSTANTS = 64 };
static unsigned bound[UNITS], drawn[DRAWS][UNITS], draws, refuse_maps, refuse_textures;
static float constants[CONSTANTS], drawn_constants[DRAWS][CONSTANTS];
static struct pipe_context real;
static __typeof__(((struct pipe_screen *)0)->resource_create) real_create;
static void spy_views(struct pipe_context *p, mesa_shader_stage stage, unsigned start,
                      unsigned count, unsigned unbind, struct pipe_sampler_view **views)
{
    if (stage == MESA_SHADER_FRAGMENT)
        for (unsigned i = 0; i < UNITS; i++)
            bound[i] = i >= start && i < start + count && views && views[i - start]
                           ? views[i - start]->texture->width0
                           : 0;
    real.set_sampler_views(p, stage, start, count, unbind, views);
}
static void spy_constants(struct pipe_context *p, mesa_shader_stage stage, unsigned index,
                          const struct pipe_constant_buffer *cb)
{
    if (stage == MESA_SHADER_FRAGMENT && !index) {
        memset(constants, 0, sizeof(constants));
        if (cb && cb->buffer_size) {
            CHECK(cb->user_buffer && cb->buffer_size <= sizeof(constants));
            memcpy(constants, cb->user_buffer, cb->buffer_size);
        }
    }
    real.set_constant_buffer(p, stage, index, cb);
}
static void spy_draw(struct pipe_context *p, const struct pipe_draw_info *info, unsigned drawid,
                     const struct pipe_draw_indirect_info *indirect,
                     const struct pipe_draw_start_count_bias *draw, unsigned n)
{
    CHECK(draws < DRAWS);
    memcpy(drawn_constants[draws], constants, sizeof(constants));
    memcpy(drawn[draws++], bound, sizeof(bound));
    real.draw_vbo(p, info, drawid, indirect, draw, n);
}
static void *spy_map(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                     unsigned usage, const struct pipe_box *box, struct pipe_transfer **out)
{
    if (refuse_maps) {
        refuse_maps--;
        return NULL;
    }
    return real.texture_map(p, r, level, usage, box, out);
}
static struct pipe_resource *spy_create(struct pipe_screen *screen, const struct pipe_resource *t)
{
    if (refuse_textures && t->target != PIPE_BUFFER) {
        refuse_textures--;
        return NULL;
    }
    return real_create(screen, t);
}
static bool drew(unsigned index, unsigned first, unsigned second)
{
    return index < draws && drawn[index][0] == first && drawn[index][1] == second;
}
static bool reads(unsigned index, float value)
{
    for (unsigned i = 0; i < CONSTANTS; i++)
        if (index < draws && drawn_constants[index][i] == value)
            return true;
    return false;
}

/* ---- the cases ---- */
enum { SIZE = 64, FIRST = 16, OTHER = 32 };
static const unsigned char bits[600 * 40];
static GLuint textures[3]; /* the last has no image */
static void bitmap(GLsizei width, GLsizei height)
{
    GL(Bitmap)(width, height, 0, 0, (GLfloat)width + 1, 0, bits);
}
static void draw(void)
{
    GL(Rectf)(0, 0, 1, 1);
    GL(Finish)();
}
static void disabled(void)
{
    GL(Disable)(GL_TEXTURE_2D);
}
static void no_image(void)
{
    GL(BindTexture)(GL_TEXTURE_2D, textures[2]);
}
static void unbound(void)
{
    GL(BindTexture)(GL_TEXTURE_2D, 0);
}
static void incomplete(void)
{
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
}
static void other_unit(void)
{
    GL(Disable)(GL_TEXTURE_2D);
    GL(ActiveTexture)(GL_TEXTURE1);
    GL(Enable)(GL_TEXTURE_2D);
    GL(BindTexture)(GL_TEXTURE_2D, textures[1]);
}
static void other_texture(void)
{
    GL(BindTexture)(GL_TEXTURE_2D, textures[1]);
}
static void deleted(void)
{
    GL(DeleteTextures)(1, textures);
}
/* What changes nothing that a bitmap depends on parts none. */
static void together(void)
{
    GL(BindTexture)(GL_TEXTURE_2D, textures[1]);
    GL(Enable)(GL_TEXTURE_2D);
    bitmap(8, 8);
    GL(PixelStorei)(GL_UNPACK_ALIGNMENT, 1);
    bitmap(8, 8);
    GL(RasterPos2f)(0, 0);
    bitmap(8, 8);
    GL(WindowPos3f)(SIZE / 2, SIZE / 2, .5f);
    bitmap(8, 8);
    CHECK(!draws);
    GL(Disable)(GL_TEXTURE_2D);
    CHECK(draws == 1 && drew(0, OTHER, HELD));
}
/* Stored vertices and bitmaps are drawn in the order of their calls. */
static void between_vertices(void)
{
    GL(Rectf)(0, 0, 1, 1);
    bitmap(8, 8);
    CHECK(draws == 1 && drew(0, 0, 0));
    GL(Rectf)(0, 0, 1, 1);
    bitmap(8, 8);
    CHECK(draws == 3 && drew(1, HELD, 0) && drew(2, 0, 0));
    GL(Finish)();
    CHECK(draws == 4 && drew(3, HELD, 0));
}
static void blending(void)
{
    GL(Enable)(GL_TEXTURE_2D);
    bitmap(8, 8);
    GL(Enable)(GL_BLEND);
    bitmap(8, 8);
    CHECK(draws == 1);
    GL(Disable)(GL_BLEND);
    GL(Disable)(GL_TEXTURE_2D);
    CHECK(draws == 2);
}
/* What reads neither a texture nor the fog stays held through changes of matrix and colour, however
 * many: a new colour before glRasterPos marks stored vertices though there are none. */
static void moved(void)
{
    bitmap(8, 8);
    for (unsigned i = 0; i < 4; i++) {
        GL(Translatef)(0, 0, 0);
        GL(Color4f)(1, 1, 1, 1);
        GL(RasterPos2f)(0, 0);
        bitmap(8, 8);
    }
    GL(Translatef)(0, 0, 0);
    CHECK(!draws);
    GL(Finish)();
    CHECK(draws == 1 && drew(0, HELD, 0));
}
/* glXBindTexImageEXT gives the bound texture other storage without a call of GL. */
static void pixmap(void)
{
    struct st_context *st = st_context((struct gl_context *)_mesa_glapi_get_context());
    const struct pipe_resource template = {.target = PIPE_TEXTURE_2D,
                                           .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                           .width0 = FIRST,
                                           .height0 = FIRST,
                                           .depth0 = 1,
                                           .array_size = 1,
                                           .bind = PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource *storage = real_create(st->screen, &template);
    CHECK(storage);
    GL(Enable)(GL_TEXTURE_2D);
    bitmap(8, 8);
    CHECK(st_context_teximage(st, GL_TEXTURE_2D, 0, storage->format, storage, false));
    pipe_resource_reference(&storage, NULL);
    draw();
    CHECK(draws == 2 && drew(0, OTHER, HELD) && drew(1, FIRST, 0));
    GL(Disable)(GL_TEXTURE_2D);
}
/* Another thread's context takes the image of a held bitmap's texture, and this one notices at the
 * glRasterPos after a new colour: what the bitmap reads is undefined, but it does not crash. */
static void *other_context(void *share)
{
    struct st_context *held = share;
    struct st_context *st = gl_context_current(held->frontend_screen, API_OPENGL_COMPAT, held);
    GL(BindTexture)(GL_TEXTURE_2D, textures[1]);
    GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    CHECK(st_api_make_current(NULL, NULL, NULL));
    st_destroy_context(st);
    return NULL;
}
static void shared_texture(void)
{
    pthread_t thread;
    GL(Enable)(GL_TEXTURE_2D);
    bitmap(8, 8);
    CHECK(!pthread_create(&thread, NULL, other_context,
                          st_context((struct gl_context *)_mesa_glapi_get_context())));
    CHECK(!pthread_join(thread, NULL));
    GL(Color4f)(1, 1, 0, 1);
    GL(RasterPos2f)(0, 0);
    draw();
    CHECK(draws == 2);
    GL(Disable)(GL_TEXTURE_2D);
}
static void fog_colour(void)
{
    static const GLfloat before[4] = {.25f, 0, 0, 1}, after[4] = {.75f, 0, 0, 1};
    GL(Enable)(GL_FOG);
    GL(Fogfv)(GL_FOG_COLOR, before);
    bitmap(8, 8);
    GL(Fogfv)(GL_FOG_COLOR, after);
    draw();
    CHECK(draws == 2 && reads(0, .25f) && !reads(0, .75f) && reads(1, .75f));
    GL(Disable)(GL_FOG);
}
static void uniform(void)
{
    const char *source = "uniform vec4 u; void main() { gl_FragColor = u; }";
    const GLuint shader = GL(CreateShader)(GL_FRAGMENT_SHADER), program = GL(CreateProgram)();
    GL(ShaderSource)(shader, 1, &source, NULL);
    GL(CompileShader)(shader);
    GL(AttachShader)(program, shader);
    GL(LinkProgram)(program);
    GL(UseProgram)(program);
    const GLint u = GL(GetUniformLocation)(program, "u");
    GL(Uniform4f)(u, .25f, 0, 0, 1);
    bitmap(8, 8);
    GL(Uniform4f)(u, .75f, 0, 0, 1);
    draw();
    CHECK(draws == 2 && reads(0, .25f) && !reads(0, .75f) && reads(1, .75f));
    GL(UseProgram)(0);
    GL(DeleteShader)(shader);
    GL(DeleteProgram)(program);
}
static void small_and_large(void)
{
    /* two in one draw, ahead of the one too large to hold */
    bitmap(8, 8);
    bitmap(8, 8);
    CHECK(!draws);
    bitmap(16, 40);
    CHECK(draws == 2 && drew(0, HELD, 0) && drew(1, 16, 0));
    bitmap(600, 8);
    CHECK(draws == 3 && drew(2, 600, 0));
}
/* A refusal of the held bitmaps' map sends the bitmap to a texture of its own; one of that too is an
 * error. */
static void no_map(void)
{
    refuse_maps = 1;
    bitmap(8, 8);
    CHECK(GL(GetError)() == GL_NO_ERROR && draws == 1 && drew(0, 8, 0));
    refuse_maps = 2;
    bitmap(8, 8);
    CHECK(GL(GetError)() == GL_OUT_OF_MEMORY && draws == 1 && !refuse_maps);
    refuse_maps = 1;
    bitmap(16, 40);
    CHECK(GL(GetError)() == GL_OUT_OF_MEMORY && draws == 1 && !refuse_maps);
    bitmap(8, 8); /* memory again: held */
    CHECK(GL(GetError)() == GL_NO_ERROR && draws == 1);
    draw();
    CHECK(draws == 3 && drew(1, HELD, 0) && drew(2, 0, 0));
}
/* No image and no pixel buffer: nothing to draw, and no error. */
static void no_image_pointer(void)
{
    GL(Bitmap)(8, 8, 0, 0, 9, 0, NULL);
    GL(Bitmap)(600, 40, 0, 0, 0, 0, NULL);
    CHECK(GL(GetError)() == GL_NO_ERROR);
    draw();
}
/* The draw of held bitmaps makes the next ones' texture, so its refusal shows at the next bitmap. */
static void no_texture(void)
{
    bitmap(8, 8);
    refuse_textures = 3;
    draw();
    CHECK(draws == 2 && drew(0, HELD, 0) && refuse_textures == 2);
    bitmap(8, 8);
    CHECK(GL(GetError)() == GL_OUT_OF_MEMORY && draws == 2 && !refuse_textures);
    bitmap(8, 8); /* memory again: held */
    CHECK(GL(GetError)() == GL_NO_ERROR && draws == 2);
    draw();
    CHECK(draws == 4 && drew(2, HELD, 0) && drew(3, 0, 0));
}

int main(void)
{
    static const struct {
        const char *title;
        void (*change)(void);
        unsigned after; /* the texture that the draw after the change reads */
    } changes[] = {{"texturing off", disabled, 0},      {"a texture without an image", no_image, 0},
                   {"no texture", unbound, 0},          {"an incomplete texture", incomplete, 0},
                   {"another unit", other_unit, OTHER}, {"another texture", other_texture, OTHER},
                   {"a deleted texture", deleted, 0}};
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    real_create = screen->resource_create;
    screen->resource_create = spy_create;
    struct pipe_frontend_screen frontend = {.screen = screen};
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    real = *st->pipe;
    st->pipe->set_sampler_views = spy_views;
    st->pipe->set_constant_buffer = spy_constants;
    st->pipe->draw_vbo = spy_draw;
    st->pipe->texture_map = spy_map;
    gl_target(SIZE);
    GL(RasterPos2f)(0, 0);
    GL(GenTextures)(3, textures);
    for (unsigned i = 0; i < 2; i++) {
        const GLsizei size = i ? OTHER : FIRST;
        GL(BindTexture)(GL_TEXTURE_2D, textures[i]);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA, size, size, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(changes); i++) {
        title = changes[i].title;
        GL(ActiveTexture)(GL_TEXTURE1);
        GL(Disable)(GL_TEXTURE_2D);
        GL(ActiveTexture)(GL_TEXTURE0);
        GL(Enable)(GL_TEXTURE_2D);
        GL(BindTexture)(GL_TEXTURE_2D, textures[0]);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        draws = 0;
        bitmap(8, 8);
        CHECK(!draws);
        changes[i].change();
        draw();
        CHECK(draws == 2 && drew(0, FIRST, HELD));
        CHECK(drawn[1][0] == changes[i].after || drawn[1][1] == changes[i].after);
        CHECK(GL(GetError)() == GL_NO_ERROR);
    }
    GL(ActiveTexture)(GL_TEXTURE0);
    GL(Disable)(GL_TEXTURE_2D);
    static const struct {
        const char *title;
        void (*run)(void);
    } cases[] = {{"bitmaps together", together},
                 {"vertices between bitmaps", between_vertices},
                 {"blending", blending},
                 {"a move", moved},
                 {"a pixmap", pixmap},
                 {"a texture of two contexts", shared_texture},
                 {"a fog colour", fog_colour},
                 {"a uniform", uniform},
                 {"small and large bitmaps", small_and_large},
                 {"no image", no_image_pointer},
                 {"no memory for a map", no_map},
                 {"no memory for a texture", no_texture}};
    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        title = cases[i].title;
        GL(RasterPos2f)(0, 0);
        draws = 0;
        cases[i].run();
    }
    title = "the end";
    CHECK(st_api_make_current(NULL, NULL, NULL));
    st_destroy_context(st);
    st_screen_destroy(&frontend);
    screen->destroy(screen);
    CHECK(!captable_held());
    printf("poulsback-bitmaps: PASS\n");
    return 0;
}

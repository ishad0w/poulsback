// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Texture framebuffers through a GL context of the locked Mesa on the product's screen and context,
 * over the capability table's kernel (test_captable_kernel.c). With each of these formats a level of
 * a 2D texture, a cube's face, a rectangle and a volume's slice make a complete framebuffer, and a
 * clear and a draw of it reach the GPU. Wine's Direct3D asks for each kind of texture and renders to
 * none in a format whose answers differ, so a program with a 16-bit back buffer would not start.
 * What an sRGB slice's jobs read is not decoded, and a copy into such a volume is no draw.
 *
 * usage: poulsback-framebuffer-formats */
#include "test_captable.h"
#include "poulsback_context_private.h"
#include "poulsback_metrics.h"
#include "poulsback_public.h"
#include "pipe/p_screen.h"
#include "util/u_inlines.h"
#include "util/u_math.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            _exit(1);                                                                              \
        }                                                                                          \
    } while (0)
#include "test_gl_context.h"

/* The draws and clears left out since the last reset. */
static unsigned skipped;
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    skipped++;
    __real_poulsback_metrics_skipped(what, why);
}
/* What the jobs of the last slices read with: the volume for the slice's old texels and for the
 * slices around it, and the staging image. */
static struct read {
    uint32_t words[2]; /* without the address */
    uint32_t result, decode;
} reads[16];
static unsigned read_count;
int __real_poulsback_context_slice_texture(struct pipe_resource *, unsigned,
                                           struct poulsback_fragment_texture *,
                                           struct poulsback_texture_capture *, const char **);
int __wrap_poulsback_context_slice_texture(struct pipe_resource *, unsigned,
                                           struct poulsback_fragment_texture *,
                                           struct poulsback_texture_capture *, const char **);
int __wrap_poulsback_context_slice_texture(struct pipe_resource *r, unsigned level,
                                           struct poulsback_fragment_texture *t,
                                           struct poulsback_texture_capture *capture,
                                           const char **refusal)
{
    const int e = __real_poulsback_context_slice_texture(r, level, t, capture, refusal);
    CHECK(!e);
    reads[read_count++ % ARRAY_SIZE(reads)] =
        (struct read){.words = {t->words.word[0], t->words.word[1]},
                      .result = t->form.result,
                      .decode = t->form.decode};
    return e;
}

static const struct format {
    GLenum internal, format, type;
} formats[] = {{GL_RGB565, GL_RGB, GL_UNSIGNED_SHORT_5_6_5},
               {GL_RGB5, GL_RGB, GL_UNSIGNED_SHORT_5_6_5},
               {GL_RGB5, GL_BGRA, GL_UNSIGNED_SHORT_1_5_5_5_REV},
               {GL_RGB5_A1, GL_BGRA, GL_UNSIGNED_SHORT_1_5_5_5_REV},
               {GL_RGB4, GL_BGRA, GL_UNSIGNED_SHORT_4_4_4_4_REV},
               {GL_RGBA4, GL_BGRA, GL_UNSIGNED_SHORT_4_4_4_4_REV},
               {GL_RGB8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV},
               {GL_RGBA8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV},
               {GL_RGBA8, GL_RGBA, GL_UNSIGNED_BYTE},
               {GL_SRGB8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV},
               {GL_SRGB8_ALPHA8, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV}};
/* Powers of two and other sizes, a level alone and one of a chain. */
static const struct image {
    GLenum target;
    GLsizei width, height;
    GLint level;
} images[] = {{GL_TEXTURE_2D, 32, 32, 0},        {GL_TEXTURE_2D, 40, 24, 0},
              {GL_TEXTURE_2D, 64, 16, 1},        {GL_TEXTURE_2D, 40, 24, 1},
              {GL_TEXTURE_CUBE_MAP, 32, 32, 0},  {GL_TEXTURE_CUBE_MAP, 40, 40, 0},
              {GL_TEXTURE_CUBE_MAP, 64, 64, 2},  {GL_TEXTURE_RECTANGLE, 32, 32, 0},
              {GL_TEXTURE_RECTANGLE, 40, 24, 0}, {GL_TEXTURE_3D, 32, 32, 0},
              {GL_TEXTURE_3D, 40, 24, 0},        {GL_TEXTURE_3D, 64, 64, 1}};

/* Defines level L of the bound texture of IMAGE. */
static void define_level(const struct image *image, const struct format *f, GLint l)
{
    const GLsizei width = u_minify(image->width, l), height = u_minify(image->height, l);
    if (image->target == GL_TEXTURE_3D)
        GL(TexImage3D)(GL_TEXTURE_3D, l, f->internal, width, height, u_minify(4, l), 0, f->format,
                       f->type, NULL);
    else if (image->target == GL_TEXTURE_CUBE_MAP)
        for (GLenum face = 0; face < 6; face++)
            GL(TexImage2D)(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, l, f->internal, width, height, 0,
                           f->format, f->type, NULL);
    else
        GL(TexImage2D)(image->target, l, f->internal, width, height, 0, f->format, f->type, NULL);
}
static void render(const struct image *image, const struct format *f)
{
    GLuint texture, framebuffer;
    GL(GenTextures)(1, &texture);
    GL(BindTexture)(image->target, texture);
    GL(TexParameteri)(image->target, GL_TEXTURE_MIN_FILTER,
                      image->level ? GL_NEAREST_MIPMAP_NEAREST : GL_NEAREST);
    for (GLint l = 0; l <= (image->level ? 6 : 0); l++)
        define_level(image, f, l);
    GL(GenFramebuffers)(1, &framebuffer);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer);
    if (image->target == GL_TEXTURE_3D)
        GL(FramebufferTexture3D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_3D, texture,
                                 image->level, 1);
    else
        GL(FramebufferTexture2D)(
            GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
            image->target == GL_TEXTURE_CUBE_MAP ? GL_TEXTURE_CUBE_MAP_NEGATIVE_Y : image->target,
            texture, image->level);
    CHECK(GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    GL(BindTexture)(image->target, 0);
    GL(Viewport)(0, 0, u_minify(image->width, image->level), u_minify(image->height, image->level));
    skipped = captable_kernel.submits = read_count = 0;
    GL(Clear)(GL_COLOR_BUFFER_BIT);
    GL(Rectf)(0, 0, 0.5f, 0.5f);
    GL(Flush)();
    GL(Rectf)(0, 0, 0.5f, 0.5f); /* onto the old texels */
    GL(Flush)();
    CHECK(GL(GetError)() == GL_NO_ERROR && !skipped && captable_kernel.submits);
    GL(DeleteFramebuffers)(1, &framebuffer);
    GL(DeleteTextures)(1, &texture);
}

/* A slice of an sRGB volume keeps its old texels, and the other slices theirs, only when nothing
 * decodes them on the way: the same reads as of a UNORM volume, bit 27 of the first word clear, the
 * unit's gamma. */
static void undecoded(const struct image *image, GLenum srgb, GLenum unorm)
{
    struct format f = {unorm, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV};
    struct read same[ARRAY_SIZE(reads)];
    render(image, &f);
    const unsigned n = read_count;
    memcpy(same, reads, sizeof(same));
    f.internal = srgb;
    render(image, &f);
    CHECK(n == 5 && read_count == n && !memcmp(same, reads, n * sizeof(*same)));
    for (unsigned i = 0; i < n; i++)
        CHECK(!(reads[i].words[0] & 1u << 27) && !reads[i].decode);
}
/* The jobs of one copy from a texture framebuffer in FROM into a slice of a volume in TO; FLIP: a
 * blit that turns it over. */
enum way { TEXTURE_COPY, BLIT, FLIP };
static unsigned copy_jobs(GLenum from, GLenum to, enum way way, GLsizei side)
{
    GLuint texture[2], framebuffer[2];
    GL(GenTextures)(2, texture);
    GL(GenFramebuffers)(2, framebuffer);
    for (unsigned i = 0; i < 2; i++) {
        const GLenum target = i ? GL_TEXTURE_3D : GL_TEXTURE_2D;
        GL(BindTexture)(target, texture[i]);
        GL(TexParameteri)(target, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer[i]);
        if (i) {
            GL(TexImage3D)(GL_TEXTURE_3D, 0, to, side, side, 4, 0, GL_BGRA,
                           GL_UNSIGNED_INT_8_8_8_8_REV, NULL);
            GL(FramebufferTexture3D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, texture[i], 0,
                                     2);
        } else {
            GL(TexImage2D)(GL_TEXTURE_2D, 0, from, side, side, 0, GL_BGRA,
                           GL_UNSIGNED_INT_8_8_8_8_REV, NULL);
            GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, target, texture[i], 0);
        }
        CHECK(GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
        GL(Clear)(GL_COLOR_BUFFER_BIT);
    }
    GL(BindFramebuffer)(GL_READ_FRAMEBUFFER, framebuffer[0]);
    GL(Finish)();
    skipped = captable_kernel.submits = 0;
    if (way == TEXTURE_COPY)
        GL(CopyTexSubImage3D)(GL_TEXTURE_3D, 0, 0, 0, 1, 0, 0, side, side);
    else
        GL(BlitFramebuffer)(0, way == FLIP ? side : 0, side, way == FLIP ? 0 : side, 0, 0, side,
                            side, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    GL(Finish)();
    CHECK(GL(GetError)() == GL_NO_ERROR && !skipped);
    const unsigned jobs = captable_kernel.submits;
    GL(DeleteFramebuffers)(2, framebuffer);
    GL(DeleteTextures)(2, texture);
    return jobs;
}
/* The jobs of a blit from a 2D image into a slice of a volume, each a resource in one format read or
 * written in another. */
static unsigned view_jobs(struct pipe_context *p, enum pipe_format from, enum pipe_format from_view,
                          enum pipe_format to, enum pipe_format to_view)
{
    enum { SIZE = 32 };
    struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                              .format = from,
                              .width0 = SIZE,
                              .height0 = SIZE,
                              .depth0 = 1,
                              .array_size = 1,
                              .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource *source = p->screen->resource_create(p->screen, &t);
    t.target = PIPE_TEXTURE_3D, t.format = to, t.depth0 = 4;
    struct pipe_resource *volume = p->screen->resource_create(p->screen, &t);
    CHECK(source && volume);
    const struct pipe_box box = {.width = SIZE, .height = SIZE, .depth = 1};
    struct pipe_blit_info blit = {.src = {.resource = source, .format = from_view, .box = box},
                                  .dst = {.resource = volume, .format = to_view, .box = box},
                                  .mask = PIPE_MASK_RGBA};
    blit.dst.box.z = 1;
    skipped = captable_kernel.submits = 0;
    p->blit(p, &blit);
    p->flush(p, NULL, 0);
    pipe_resource_reference(&source, NULL);
    pipe_resource_reference(&volume, NULL);
    return captable_kernel.submits;
}
/* A copy into a volume rewrites the whole mip when it is a draw. One that keeps the texels takes the
 * CPU, also into an sRGB volume; one that turns them over or converts them does not. */
static void copies(struct pipe_context *p)
{
    const enum pipe_format linear = PIPE_FORMAT_B8G8R8A8_UNORM, srgb = PIPE_FORMAT_B8G8R8A8_SRGB;
    CHECK(!view_jobs(p, srgb, linear, srgb, linear) && !skipped);
    CHECK(view_jobs(p, srgb, srgb, linear, linear) && !skipped);
    CHECK(view_jobs(p, srgb, srgb, srgb, linear) && !skipped);
    CHECK(!view_jobs(p, linear, linear, srgb, srgb) && skipped); /* no job encodes */
    static const GLenum internal[] = {GL_RGBA8, GL_SRGB8_ALPHA8};
    for (unsigned from = 0; from < 2; from++)
        for (unsigned to = 0; to < 2; to++) {
            /* A square of 128 is drawn into in place. */
            for (GLsizei side = 32; side <= 128; side *= 4) {
                CHECK(!copy_jobs(internal[from], internal[to], TEXTURE_COPY, side));
                CHECK(!copy_jobs(internal[from], internal[to], BLIT, side));
            }
            CHECK(copy_jobs(internal[from], internal[to], FLIP, 32));
        }
}

int main(void)
{
    const int fd = captable_device();
    CHECK(fd >= 0);
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_frontend_screen frontend = {.screen = poulsback_drm_screen_create(fd, NULL)};
    CHECK(frontend.screen);
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    gl_target(64);
    for (unsigned f = 0; f < ARRAY_SIZE(formats); f++)
        for (unsigned i = 0; i < ARRAY_SIZE(images); i++)
            render(&images[i], &formats[f]);
    for (unsigned i = 0; i < ARRAY_SIZE(images); i++)
        if (images[i].target == GL_TEXTURE_3D) {
            undecoded(&images[i], GL_SRGB8, GL_RGB8);
            undecoded(&images[i], GL_SRGB8_ALPHA8, GL_RGBA8);
        }
    copies(st->pipe);
    CHECK(st_api_make_current(NULL, NULL, NULL));
    st_destroy_context(st);
    st_screen_destroy(&frontend);
    frontend.screen->destroy(frontend.screen);
    printf("poulsback-framebuffer-formats: PASS, %u formats on %u images\n",
           (unsigned)ARRAY_SIZE(formats), (unsigned)ARRAY_SIZE(images));
    return 0;
}

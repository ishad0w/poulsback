// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Uploads whose data has another layout than the texture, through a real GL context of the locked
 * Mesa on the product's screen, over the capability table's kernel (test_captable_kernel.c). Mesa
 * converts them in a map of the texture: no blit and no job is made for one.
 *
 * A mip chain with a side not a power of two keeps its power-of-two copy, resampled or a
 * container, and its trilinear draw is not skipped. The copy holds the bytes of a new chain's with
 * the same texels written in the texture's own layout, also after a part of a level is loaded
 * again. A volume gets the converted texels in the box and keeps the others.
 *
 * glGetTexImage of L8 and I8 as BGRA needs no blit either.
 *
 * usage: poulsback-texture-uploads */
#include "test_captable.h"
#include "poulsback_context_private.h"
#include "poulsback_public.h"
#include "poulsback_slab.h"
#include "sgx535_texture_layout.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "main/texobj.h"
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

static __typeof__(((struct pipe_context *)0)->blit) real_blit;
static unsigned blits;
static void count_blit(struct pipe_context *p, const struct pipe_blit_info *info)
{
    blits++;
    real_blit(p, info);
}

static struct captable_kernel begun;
static void work_begin(void)
{
    GL(Finish)();
    begun = captable_kernel;
    blits = 0;
}
/* Whether the calls since work_begin made no blit, slice or job. */
static bool work_none(const struct poulsback_context *c)
{
    CHECK(GL(GetError)() == GL_NO_ERROR && !c->error);
    GL(Finish)();
    return !blits && !c->slice && captable_kernel.submits == begun.submits &&
           captable_kernel.submits_2d == begun.submits_2d;
}

enum { WIDTH = 100, HEIGHT = 60, LAST = 6, SIZE = 64 };
/* An upload as the program gives it, the texture's own layout, and the bits of a 32-bit word of
 * the texture that hold colour. */
static const struct form {
    GLenum internal, format, type;
    enum pipe_format stored;
    uint32_t colour;
} forms[] = {
    {GL_RGB5, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, PIPE_FORMAT_B5G5R5X1_UNORM, 0x7fff7fffu},
    {GL_RGB8, GL_BGRA, GL_UNSIGNED_BYTE, PIPE_FORMAT_B8G8R8X8_UNORM, 0x00ffffffu},
};
struct chain {
    struct st_context *st;
    const struct form *form;
    GLenum target;
    int height;
};

/* COUNT texels, as the program gives them (GIVEN) or as the texture stores them. */
static void texels(const struct form *f, bool given, unsigned seed, unsigned count, void *out)
{
    for (unsigned i = 0; i < count; i++) {
        const uint32_t v = (i * 2654435761u + seed * 40503u) >> 7;
        const uint32_t g = v >> 5 & 31u;
        if (f->stored == PIPE_FORMAT_B8G8R8X8_UNORM)
            ((uint32_t *)out)[i] = v;
        else /* a green of five bits, in six where the program gives it */
            ((uint16_t *)out)[i] =
                (uint16_t)(given ? (v >> 10 & 31u) << 11 | (g << 1 | g >> 4) << 5 | (v & 31u)
                                 : v & 0x7fffu);
    }
}
/* The box of a STEP: a whole level, or after the last a part of level 1. */
static struct pipe_box step_box(const struct chain *k, unsigned step, unsigned *level)
{
    const bool part = step > LAST, row = k->height == 1;
    *level = part ? 1 : step;
    return part ? (struct pipe_box){.x = 7,
                                    .y = row ? 0 : 5,
                                    .width = 9,
                                    .height = row ? 1 : 6,
                                    .depth = 1}
                : (struct pipe_box){.width = MAX2(WIDTH >> step, 1),
                                    .height = (int16_t)MAX2(k->height >> step, 1),
                                    .depth = 1};
}
/* A new chain without texels, bound. */
static struct pipe_resource *chain_new(const struct chain *k, GLenum min, GLenum mag, GLuint *name)
{
    GL(GenTextures)(1, name);
    GL(BindTexture)(k->target, *name);
    GL(TexParameteri)(k->target, GL_TEXTURE_MIN_FILTER, (GLint)min);
    GL(TexParameteri)(k->target, GL_TEXTURE_MAG_FILTER, (GLint)mag);
    for (unsigned level = 0; level <= LAST; level++) {
        const struct pipe_box b = step_box(k, level, &level);
        if (k->target == GL_TEXTURE_1D)
            GL(TexImage1D)(k->target, (GLint)level, (GLint)k->form->internal, b.width, 0,
                           k->form->format, k->form->type, NULL);
        else
            GL(TexImage2D)(k->target, (GLint)level, (GLint)k->form->internal, b.width, b.height, 0,
                           k->form->format, k->form->type, NULL);
    }
    struct pipe_resource *r = _mesa_lookup_texture(k->st->ctx, *name)->pt;
    CHECK(GL(GetError)() == GL_NO_ERROR && r && r->format == k->form->stored &&
          r->width0 == WIDTH && r->height0 == k->height && r->last_level == LAST);
    return r;
}
/* The upload of a STEP into the bound chain, from the program's memory or from a pixel buffer. */
static void upload(const struct chain *k, unsigned step, bool buffer)
{
    static uint32_t data[WIDTH * HEIGHT];
    unsigned level;
    const struct pipe_box b = step_box(k, step, &level);
    const unsigned count = (unsigned)b.width * (unsigned)b.height;
    const void *from = data;
    GLuint name = 0;
    texels(k->form, true, step, count, data);
    if (buffer) {
        GL(GenBuffers)(1, &name);
        GL(BindBuffer)(GL_PIXEL_UNPACK_BUFFER, name);
        GL(BufferData)(GL_PIXEL_UNPACK_BUFFER, sizeof(data), data, GL_STREAM_DRAW);
        from = NULL;
    }
    if (k->target == GL_TEXTURE_1D)
        GL(TexSubImage1D)(k->target, (GLint)level, b.x, b.width, k->form->format, k->form->type,
                          from);
    else
        GL(TexSubImage2D)(k->target, (GLint)level, b.x, b.y, b.width, b.height, k->form->format,
                          k->form->type, from);
    if (buffer) {
        GL(BindBuffer)(GL_PIXEL_UNPACK_BUFFER, 0);
        GL(DeleteBuffers)(1, &name);
    }
}
/* The colour bits of R's copy, of *SIZE bytes; the caller frees them. */
static uint32_t *copy_words(struct pipe_resource *r, bool container, uint32_t colour,
                            uint32_t *bytes)
{
    struct sgx535_texture_layout l;
    struct poulsback_ws_image *image = NULL;
    void *map = NULL;
    uint64_t size = 0;
    CHECK(!(container ? poulsback_resource_container_acquire(r, &l, NULL, &image)
                      : poulsback_resource_pot_acquire(r, &l, NULL, &image)));
    CHECK(l.width == 128 && l.height == (r->height0 == 1 ? 1u : 64u));
    CHECK(!poulsback_ws_image_cpu_begin(image, POULSBACK_WS_CPU_READ, &map, &size) &&
          size >= l.size);
    uint32_t *words = malloc(l.size);
    CHECK(words);
    memcpy(words, map, l.size);
    for (unsigned i = 0; i < l.size / 4u; i++)
        words[i] &= colour;
    poulsback_ws_image_cpu_end(image);
    CHECK(!poulsback_ws_image_unref(image));
    *bytes = l.size;
    return words;
}
/* A draw that reads the bound chain, which makes its copy or refreshes it. */
static void draw(const struct chain *k, const struct poulsback_context *c)
{
    const unsigned skipped = c->skipped, submits = captable_kernel.submits;
    struct poulsback_slab_stats before, after;
    CHECK(poulsback_resource_buffer_counts(c->base.screen, &before));
    GL(Enable)(k->target);
    GL(Begin)(GL_TRIANGLES);
    GL(TexCoord2f)(0, 0), GL(Vertex2f)(-1, -1);
    GL(TexCoord2f)(3, 0), GL(Vertex2f)(1, -1);
    GL(TexCoord2f)(0, 3), GL(Vertex2f)(-1, 1);
    GL(End)();
    GL(Finish)();
    GL(Disable)(k->target);
    CHECK(c->skipped == skipped && captable_kernel.submits != submits);
    CHECK(poulsback_resource_buffer_counts(c->base.screen, &after) &&
          after.pot_rebuilds == before.pot_rebuilds + 1u);
}
static void chain_keeps_copy(const struct chain *k, bool container, bool buffer)
{
    struct poulsback_context *c = (struct poulsback_context *)k->st->pipe;
    const GLenum min = container ? GL_NEAREST_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_LINEAR,
                 mag = container ? GL_NEAREST : GL_LINEAR;
    uint32_t *before = NULL;
    GLuint loaded, plain;
    struct pipe_resource *r = chain_new(k, min, mag, &loaded);
    for (unsigned last = LAST; last <= LAST + 1; last++) {
        GL(BindTexture)(k->target, loaded);
        work_begin();
        for (unsigned step = last == LAST ? 0 : last; step <= last; step++)
            upload(k, step, buffer);
        const bool quiet = work_none(c);
        draw(k, c);
        uint32_t size, expected_size;
        uint32_t *got = copy_words(r, container, k->form->colour, &size);

        struct pipe_resource *twin = chain_new(k, min, mag, &plain);
        for (unsigned step = 0; step <= last; step++) {
            static uint32_t data[WIDTH * HEIGHT];
            unsigned level;
            const struct pipe_box b = step_box(k, step, &level);
            texels(k->form, false, step, (unsigned)b.width * (unsigned)b.height, data);
            c->base.texture_subdata(&c->base, twin, level, PIPE_MAP_WRITE, &b, data,
                                    (unsigned)b.width * util_format_get_blocksize(twin->format), 0);
        }
        uint32_t *expected = copy_words(twin, container, k->form->colour, &expected_size);
        CHECK(size == expected_size && !memcmp(got, expected, size));
        CHECK(!before || memcmp(before, got, size));
        CHECK(quiet);
        free(before);
        free(expected);
        before = got;
        GL(DeleteTextures)(1, &plain);
    }
    free(before);
    GL(DeleteTextures)(1, &loaded);
}

/* Floats into a box of an RGBA8 volume whose slices a draw could reach. */
static void volume_upload(struct st_context *st)
{
    enum { SIDE = 128, BOX = 64, X = 5, Y = 3, Z = 7 };
    struct poulsback_context *c = (struct poulsback_context *)st->pipe;
    uint32_t *all = malloc(sizeof(*all) * SIDE * SIDE * SIDE);
    float *data = malloc(sizeof(*data) * 4 * BOX * BOX * BOX);
    GLuint name;
    CHECK(all && data);
    for (unsigned i = 0; i < SIDE * SIDE * SIDE; i++)
        all[i] = i * 2654435761u;
    for (unsigned i = 0; i < BOX * BOX * BOX; i++)
        for (unsigned k = 0; k < 4; k++)
            data[4 * i + k] = (float)((i * 7 + k * 61) & 255u) / 255.0f;
    GL(GenTextures)(1, &name);
    GL(BindTexture)(GL_TEXTURE_3D, name);
    GL(TexParameteri)(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    GL(TexImage3D)(GL_TEXTURE_3D, 0, GL_RGBA8, SIDE, SIDE, SIDE, 0, GL_BGRA, GL_UNSIGNED_BYTE, all);
    struct pipe_resource *r = _mesa_lookup_texture(st->ctx, name)->pt;
    CHECK(r && r->format == PIPE_FORMAT_B8G8R8A8_UNORM);
    for (unsigned z = 0; z < SIDE; z++)
        CHECK(!poulsback_context_level_target(c, r, 0, z));
    work_begin();
    GL(TexSubImage3D)(GL_TEXTURE_3D, 0, X, Y, Z, BOX, BOX, BOX, GL_RGBA, GL_FLOAT, data);
    CHECK(work_none(c));
    for (unsigned z = 0; z < BOX; z++)
        for (unsigned y = 0; y < BOX; y++)
            for (unsigned x = 0; x < BOX; x++) {
                const uint32_t v = ((z * BOX + y) * BOX + x) * 7;
                all[((Z + z) * SIDE + Y + y) * SIDE + X + x] = /* B, G, R, A */
                    ((v + 122) & 255u) | ((v + 61) & 255u) << 8 | (v & 255u) << 16 |
                    ((v + 183) & 255u) << 24;
            }
    uint32_t *got = malloc(sizeof(*got) * SIDE * SIDE * SIDE);
    CHECK(got);
    GL(GetTexImage)(GL_TEXTURE_3D, 0, GL_BGRA, GL_UNSIGNED_BYTE, got);
    CHECK(GL(GetError)() == GL_NO_ERROR && !memcmp(got, all, sizeof(*got) * SIDE * SIDE * SIDE));
    GL(DeleteTextures)(1, &name);
    free(got);
    free(data);
    free(all);
}

/* L8 and I8 are read as (L, 0, 0, 1). */
static void luminance_read(const struct poulsback_context *c)
{
    static const GLenum internal[] = {GL_LUMINANCE8, GL_INTENSITY8};
    enum { SIDE = 32 };
    unsigned char data[SIDE * SIDE], got[SIDE * SIDE][4];
    for (unsigned i = 0; i < SIDE * SIDE; i++)
        data[i] = (unsigned char)(i * 5 + i / SIDE * 3 + 1);
    for (unsigned k = 0; k < ARRAY_SIZE(internal); k++) {
        GLuint name;
        GL(GenTextures)(1, &name);
        GL(BindTexture)(GL_TEXTURE_2D, name);
        GL(TexImage2D)(GL_TEXTURE_2D, 0, (GLint)internal[k], SIDE, SIDE, 0, GL_LUMINANCE,
                       GL_UNSIGNED_BYTE, data);
        work_begin();
        GL(GetTexImage)(GL_TEXTURE_2D, 0, GL_BGRA, GL_UNSIGNED_BYTE, got);
        CHECK(work_none(c));
        for (unsigned i = 0; i < SIDE * SIDE; i++)
            CHECK(!got[i][0] && !got[i][1] && got[i][2] == data[i] && got[i][3] == 255);
        GL(DeleteTextures)(1, &name);
    }
}

int main(void)
{
    static struct pipe_frontend_screen frontend;
    setvbuf(stdout, NULL, _IOLBF, 0); /* a case that aborts leaves the lines before it */
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    frontend.screen = screen;
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    real_blit = st->pipe->blit;
    st->pipe->blit = count_blit;
    gl_target(SIZE);
    GL(PixelStorei)(GL_UNPACK_ALIGNMENT, 1);
    for (unsigned i = 0; i < 8 * ARRAY_SIZE(forms); i++) {
        const struct chain k = {.st = st,
                                .form = &forms[i / 8],
                                .target = i & 4 ? GL_TEXTURE_1D : GL_TEXTURE_2D,
                                .height = i & 4 ? 1 : HEIGHT};
        char text[96];
        snprintf(text, sizeof(text), "%s, %s chain, %s copy, from %s",
                 i / 8 ? "BGRA into RGB8" : "5_6_5 into RGB5", i & 4 ? "1D" : "2D",
                 i & 2 ? "container" : "resampled", i & 1 ? "a buffer" : "memory");
        title = text;
        chain_keeps_copy(&k, i & 2, i & 1);
        printf("ok: %s\n", title);
    }
    title = "floats into an RGBA8 volume";
    volume_upload(st);
    printf("ok: %s\n", title);
    title = "L8 and I8 read as BGRA";
    luminance_read((struct poulsback_context *)st->pipe);
    printf("ok: %s\n", title);
    title = "the end";
    st_destroy_context(st);
    screen->destroy(screen);
    CHECK(!captable_held());
    return 0;
}

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Draws that take the resolved state of an earlier one
 * (docs/internals/mesa/draw-state.md#kept-draws), through a real GL context of the locked Mesa on
 * the product's screen, over the capability table's kernel (test_captable_kernel.c), which runs no
 * job.
 *
 * Each case draws in a first state, in a second one that differs from it in one thing, and in both
 * again; once with kept draws and once without. What reaches the frame writer has to be the same:
 * the vertex program and its constants, the pixel state with its constants, state words and
 * textures, and the shape. The draws of the first round that took a kept one are counted, as a
 * comparison of nothing with nothing would pass, too, and so are the copies of constant memory, whose
 * words are compared in place of their address. Two draws of one fragment under one
 * generation have the same pixel state, because the writer takes its last one again by these. Then
 * what ends a kept draw (its frame, its program), how many are kept, and the pause of a client
 * whose every draw is new.
 *
 * usage: poulsback-kept-draws */
#include "test_captable.h"
#include "poulsback_context_private.h"
#include "poulsback_metrics.h"
#include "poulsback_public.h"
#include "util/hash_table.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include <stdio.h>
#include <stdlib.h>

static const char *title = "setup";
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: %s: CHECK failed: %s\n", __FILE__, __LINE__, title, #x);       \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
#include "test_gl_context.h"

/* what the frame writer got of each draw since begin() */
enum { DRAWS = 128 };
static struct drawn {
    uint64_t vertex_program;
    const struct poulsback_frame_fragment *source;
    uint32_t vertex_constants[SGX535_VERTEX_CONSTANTS];
    uint32_t pixel_constants[SGX535_FS_MAX_CONSTANTS];
    struct poulsback_frame_fragment pixel; /* without its pointers and GENERATION */
    struct poulsback_frame_shape shape;
    uint32_t vertex_constant_count, indices, generation;
    uint32_t tc_count, clip_planes, element_count, constants_serial;
    struct poulsback_frame_gpu_element element[POULSBACK_FRAME_GPU_ELEMENTS];
    uint8_t tc[POULSBACK_FRAME_TCS];
    bool color, flat, points, lines;
} drawn[2][DRAWS];
static unsigned draws, side, stores, hits, generic, skipped;
static bool ends_frame; /* the next capture of textures */
int __real_poulsback_context_textures_capture(struct poulsback_context *, mesa_shader_stage,
                                              uint32_t, uint32_t,
                                              struct poulsback_fragment_texture *, const char **,
                                              struct poulsback_texture_capture *);
int __wrap_poulsback_context_textures_capture(struct poulsback_context *, mesa_shader_stage,
                                              uint32_t, uint32_t,
                                              struct poulsback_fragment_texture *, const char **,
                                              struct poulsback_texture_capture *);
int __wrap_poulsback_context_textures_capture(struct poulsback_context *c, mesa_shader_stage stage,
                                              uint32_t mask, uint32_t box_units,
                                              struct poulsback_fragment_texture *t,
                                              const char **refusal,
                                              struct poulsback_texture_capture *capture)
{
    if (ends_frame)
        CHECK(!poulsback_context_flush_frame(c));
    ends_frame = false;
    return __real_poulsback_context_textures_capture(c, stage, mask, box_units, t, refusal,
                                                     capture);
}
/* The copies of constant memory since begin(), and the draws that read one. */
static struct {
    uint32_t address, bytes;
    const uint8_t *words;
} copied[DRAWS];
static unsigned copies, readers;
int __real_poulsback_vertex_stream_memory(struct poulsback_ws_render *, const void *, uint32_t,
                                          const void *, uint32_t, uint32_t, uint32_t *, void **);
int __wrap_poulsback_vertex_stream_memory(struct poulsback_ws_render *, const void *, uint32_t,
                                          const void *, uint32_t, uint32_t, uint32_t *, void **);
int __wrap_poulsback_vertex_stream_memory(struct poulsback_ws_render *r, const void *lead,
                                          uint32_t lead_bytes, const void *cb0, uint32_t bytes,
                                          uint32_t mask_slot, uint32_t *out, void **copy)
{
    void *at;
    const int e =
        __real_poulsback_vertex_stream_memory(r, lead, lead_bytes, cb0, bytes, mask_slot, out, &at);
    CHECK(!e && copies < DRAWS);
    copied[copies].address = out[0], copied[copies].bytes = lead_bytes + bytes;
    copied[copies++].words = (const uint8_t *)at - lead_bytes;
    if (copy)
        *copy = at;
    return e;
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
    CHECK(draws < DRAWS && g->fragment);
    struct drawn *d = &drawn[side][draws++];
    memset(d, 0, sizeof(*d));
    d->vertex_program = g->program->id;
    d->vertex_constant_count = g->constant_count;
    memcpy(d->vertex_constants, g->constants, g->constant_count * 4u);
    d->source = g->fragment, d->pixel = *g->fragment;
    memcpy(d->pixel_constants, g->fragment->constants, g->fragment->constant_count * 4u);
    /* what lies there in place of the address, which another round has not */
    for (unsigned k = 0; k < copies && g->fragment->constant_count; k++)
        if (d->pixel_constants[0] == copied[k].address) {
            d->pixel_constants[0] = _mesa_hash_data(copied[k].words, copied[k].bytes);
            readers++;
            break;
        }
    d->pixel.words = d->pixel.constants = NULL;
    d->generation = g->fragment->generation, d->pixel.generation = 0;
    d->shape = *shape;
    d->indices = g->count;
    d->constants_serial = g->constants_serial;
    d->element_count = g->element_count;
    memcpy(d->element, g->element, g->element_count * sizeof(g->element[0]));
    d->tc_count = g->tc_count, d->clip_planes = g->clip_planes;
    memcpy(d->tc, g->tc, g->tc_count);
    d->color = g->color, d->flat = g->flat, d->points = g->points, d->lines = g->lines;
    return __real_poulsback_ws_render_draw_gpu(r, shape, g);
}
void __real_poulsback_metrics_kept(bool);
void __wrap_poulsback_metrics_kept(bool);
void __wrap_poulsback_metrics_kept(bool again)
{
    *(again ? &hits : &stores) += 1u;
    __real_poulsback_metrics_kept(again);
}
void __real_poulsback_metrics_fold_generic(void);
void __wrap_poulsback_metrics_fold_generic(void);
void __wrap_poulsback_metrics_fold_generic(void)
{
    generic++;
    __real_poulsback_metrics_fold_generic();
}
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    fprintf(stderr, "skipped: %s\n", why);
    skipped++;
    __real_poulsback_metrics_skipped(what, why);
}

static bool same_pixel(const struct drawn *a, const struct drawn *b)
{
    return a->pixel.id == b->pixel.id && a->pixel.instruction_count == b->pixel.instruction_count &&
           a->pixel.temps == b->pixel.temps && a->pixel.phase2 == b->pixel.phase2 &&
           a->pixel.primary == b->pixel.primary &&
           a->pixel.iteration_count == b->pixel.iteration_count &&
           !memcmp(a->pixel.iteration, b->pixel.iteration, a->pixel.iteration_count * 4u) &&
           a->pixel.constant_count == b->pixel.constant_count &&
           !memcmp(a->pixel_constants, b->pixel_constants, sizeof(a->pixel_constants)) &&
           a->pixel.isp_groups == b->pixel.isp_groups &&
           !memcmp(a->pixel.isp, b->pixel.isp, sizeof(a->pixel.isp)) &&
           a->pixel.texture_mask == b->pixel.texture_mask &&
           !memcmp(a->pixel.texture, b->pixel.texture, sizeof(a->pixel.texture)) &&
           a->pixel.texture_bo_count == b->pixel.texture_bo_count &&
           !memcmp(a->pixel.texture_bo, b->pixel.texture_bo, a->pixel.texture_bo_count * 4u) &&
           a->pixel.has_viewport == b->pixel.has_viewport &&
           !memcmp(a->pixel.viewport, b->pixel.viewport, sizeof(a->pixel.viewport)) &&
           a->pixel.per_instance == b->pixel.per_instance && a->pixel.base == b->pixel.base;
}
static uint32_t
    vertices; /* the vertex buffer's handle: only its rows lie at one place in both rounds */
static bool same_elements(const struct drawn *a, const struct drawn *b)
{
    bool same = a->element_count == b->element_count;
    for (unsigned i = 0; same && i < a->element_count; i++)
        same =
            (a->element[i].handle == vertices) == (b->element[i].handle == vertices) &&
            (a->element[i].handle != vertices || a->element[i].address == b->element[i].address) &&
            a->element[i].dwords == b->element[i].dwords &&
            a->element[i].stride == b->element[i].stride;
    return same;
}
static bool same(const struct drawn *a, const struct drawn *b)
{
    return same_pixel(a, b) && same_elements(a, b) && a->vertex_program == b->vertex_program &&
           a->vertex_constant_count == b->vertex_constant_count &&
           !memcmp(a->vertex_constants, b->vertex_constants, sizeof(a->vertex_constants)) &&
           !memcmp(&a->shape, &b->shape, sizeof(a->shape)) && a->indices == b->indices &&
           a->tc_count == b->tc_count && !memcmp(a->tc, b->tc, sizeof(a->tc)) &&
           a->clip_planes == b->clip_planes && a->color == b->color && a->flat == b->flat &&
           a->points == b->points && a->lines == b->lines;
}

static struct poulsback_context *driver;
/* A new frame and what counts in it, with kept draws or without. */
static void begin(bool kept)
{
    GL(Clear)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    GL(Flush)();
    GL(Clear)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    driver->kept.missed = driver->kept.rest = 0;
    driver->kept.pause = kept ? 0 : UINT16_MAX;
    side = kept ? 0 : 1, draws = stores = hits = generic = 0;
    copies = readers = 0;
}
static void end(void)
{
    GL(Flush)();
    CHECK(GL(GetError)() == GL_NO_ERROR && !skipped);
    for (unsigned a = 0; a < draws; a++)
        for (unsigned b = 0; b < a; b++) {
            const struct drawn *x = &drawn[side][a], *y = &drawn[side][b];
            CHECK(!x->constants_serial || x->constants_serial != y->constants_serial ||
                  x->vertex_program != y->vertex_program ||
                  !memcmp(x->vertex_constants, y->vertex_constants, sizeof(x->vertex_constants)));
            CHECK(x->source != y->source || x->pixel.id != y->pixel.id ||
                  x->generation != y->generation || same_pixel(x, y));
        }
}
static void draw(void)
{
    GL(DrawArrays)(GL_TRIANGLES, 0, 6);
}

enum { SIZE = 64, TEXTURES = 9 };
/* their sizes, two of them no powers of two */
static const GLsizei width[TEXTURES] = {64, 64, 64, 32, 64, 64, 40, 24, 64};
static GLuint texture[TEXTURES], program[7], framebuffer[2], query;
static GLint tint, place, last, density, shades;
static bool asked; /* the query is active */

static void bind(unsigned t)
{
    GL(BindTexture)(GL_TEXTURE_2D, texture[t]);
}
static void set_texture(bool b)
{
    bind(b ? 1 : 0);
}
static void set_format(bool b)
{
    bind(b ? 2 : 0);
}
static void set_size(bool b)
{
    bind(b ? 3 : 0);
}
static void set_filter(bool b)
{
    bind(b ? 4 : 0);
}
static void set_wrap(bool b)
{
    bind(b ? 5 : 0);
}
static void set_odd_size(bool b)
{
    bind(b ? 7 : 6);
}
static void set_matrix(bool b)
{
    GL(LoadIdentity)();
    if (b)
        GL(Translatef)(0.25f, 0, 0);
}
static void set_environment(bool b)
{
    static const GLfloat colour[2][4] = {{0.25f, 0.5f, 0.75f, 1}, {0.5f, 0.5f, 0.125f, 1}};
    GL(TexEnvi)(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_BLEND);
    GL(TexEnvfv)(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, colour[b]);
}
static void set_blend(bool b)
{
    (b ? GL(Enable) : GL(Disable))(GL_BLEND);
}
static void set_blend_function(bool b)
{
    GL(Enable)(GL_BLEND);
    GL(BlendFunc)(GL_SRC_ALPHA, b ? GL_ONE : GL_ONE_MINUS_SRC_ALPHA);
}
static void set_blend_colour(bool b)
{
    GL(Enable)(GL_BLEND);
    GL(BlendFunc)(GL_CONSTANT_COLOR, GL_ZERO);
    GL(BlendColor)(b ? 0.25f : 0.75f, 0.5f, 0.5f, 1);
}
static void set_depth_function(bool b)
{
    GL(DepthFunc)(b ? GL_GEQUAL : GL_LEQUAL);
}
static void set_depth_mask(bool b)
{
    GL(DepthMask)(!b);
}
static void set_stencil_reference(bool b)
{
    GL(Enable)(GL_STENCIL_TEST);
    GL(StencilFunc)(GL_EQUAL, b ? 5 : 1, 255);
}
static void set_alpha_reference(bool b)
{
    GL(Enable)(GL_ALPHA_TEST);
    GL(AlphaFunc)(GL_GREATER, b ? 0.25f : 0.75f);
}
static void set_colour_mask(bool b)
{
    GL(ColorMask)(1, !b, 1, 1);
}
static void set_culling(bool b)
{
    GL(Enable)(GL_CULL_FACE);
    GL(CullFace)(b ? GL_BACK : GL_FRONT);
}
static void set_offset(bool b)
{
    GL(Enable)(GL_POLYGON_OFFSET_FILL);
    GL(PolygonOffset)(b ? -1.0f : 0.0f, -2);
}
static void set_viewport(bool b)
{
    GL(Viewport)(0, 0, b ? SIZE / 2 : SIZE, SIZE);
}
static void set_scissor(bool b)
{
    GL(Enable)(GL_SCISSOR_TEST);
    GL(Scissor)(4, 4, b ? 8 : 48, 48);
}
static void set_target(bool b)
{
    GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer[b]);
}
static void set_program(bool b)
{
    GL(UseProgram)(program[b]);
}
/* Only the form differs: fixed function has another program for another format, and of two filtered
 * textures only one has the bias of its coordinates. */
static void set_form(bool b)
{
    GL(UseProgram)(program[1]);
    bind(b ? 8 : 4);
}
static void set_uniform(bool b)
{
    GL(UseProgram)(program[0]);
    GL(Uniform4f)(tint, b ? 0.25f : 0.75f, 0.5f, 0.5f, 1);
}
static void set_vertex_uniform(bool b)
{
    GL(UseProgram)(program[0]);
    GL(Uniform4f)(place, b ? 0.25f : 0.0f, 0, 0, 0);
}
static void set_shading(bool b)
{
    GL(ShadeModel)(b ? GL_FLAT : GL_SMOOTH);
}
static void set_front(bool b)
{
    GL(Enable)(GL_CULL_FACE);
    GL(FrontFace)(b ? GL_CW : GL_CCW);
}
static void set_logic(bool b)
{
    GL(Enable)(GL_COLOR_LOGIC_OP);
    GL(LogicOp)(b ? GL_COPY_INVERTED : GL_COPY);
}
static void set_depth_range(bool b)
{
    GL(DepthRange)(b ? 0.5 : 0.0, 1);
}
static void set_vertex_format(bool b)
{
    GL(TexCoordPointer)(b ? 3 : 2, GL_FLOAT, 5 * sizeof(GLfloat), (void *)(3 * sizeof(GLfloat)));
}
static void set_vertex_offset(bool b)
{
    GL(VertexPointer)(3, GL_FLOAT, 5 * sizeof(GLfloat), (void *)(b ? 5 * sizeof(GLfloat) : 0));
}
static void set_second_unit(bool b)
{
    GL(UseProgram)(program[3]);
    GL(ActiveTexture)(GL_TEXTURE1);
    bind(b ? 1 : 0);
    GL(ActiveTexture)(GL_TEXTURE0);
}
/* The program folds a density of 0 alone: at another it is no program in place of a variant. */
static void set_density(bool b)
{
    GL(UseProgram)(program[4]);
    GL(Uniform1f)(density, b ? 0.25f : 0.5f);
}
static void set_table_texture(bool b)
{
    GL(UseProgram)(program[5]);
    bind(b ? 1 : 0);
}
static void set_indexed_uniform(bool b)
{
    static const GLfloat shade[2][4] = {{0.25f, 0.5f, 0.75f, 1}, {0.5f, 0.5f, 0.125f, 1}};
    GL(UseProgram)(program[6]);
    GL(Uniform4fv)(shades, 1, shade[b]);
}
static void set_clip_plane(bool b)
{
    (b ? GL(Enable) : GL(Disable))(GL_CLIP_PLANE0);
}
static void set_image(bool b)
{
    const GLubyte texel[4] = {b, 1, 2, 3};
    GL(TexSubImage2D)(GL_TEXTURE_2D, 0, 0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, texel);
}
/* past the 256 bytes that are compared by value */
static void set_long_uniforms(bool b)
{
    GL(UseProgram)(program[2]);
    GL(Uniform4f)(last, b ? 0.25f : 0.75f, 0.5f, 0.5f, 1);
}
static void set_clear(bool b)
{
    GL(ClearDepth)(b ? 0.5 : 1.0);
    GL(Clear)(GL_DEPTH_BUFFER_BIT);
}
/* A clear of all planes drops the draws before it: the next ones are another job's, which has
 * another background. */
static void set_clear_colour(bool b)
{
    GL(ClearColor)(b ? 0.5f : 0.25f, 0.5f, 0.75f, 1);
    GL(Clear)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
}
static void set_query(bool b)
{
    if (b)
        GL(BeginQuery)(GL_SAMPLES_PASSED, query);
    else if (asked)
        GL(EndQuery)(GL_SAMPLES_PASSED);
    asked = b;
}
/* as the draws before the cases find it */
static void plain(void)
{
    set_query(false);
    GL(ClearColor)(0.25f, 0.5f, 0.75f, 1);
    set_vertex_format(false), set_vertex_offset(false);
    set_shading(false), set_depth_range(false), set_clip_plane(false);
    GL(FrontFace)(GL_CCW);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer[0]);
    GL(UseProgram)(0);
    bind(0);
    set_matrix(false);
    GL(TexEnvi)(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    static const GLenum off[] = {GL_BLEND,         GL_STENCIL_TEST,        GL_ALPHA_TEST,
                                 GL_CULL_FACE,     GL_POLYGON_OFFSET_FILL, GL_SCISSOR_TEST,
                                 GL_COLOR_LOGIC_OP};
    for (unsigned i = 0; i < ARRAY_SIZE(off); i++)
        GL(Disable)(off[i]);
    GL(Enable)(GL_DEPTH_TEST);
    GL(DepthFunc)(GL_LEQUAL);
    GL(DepthMask)(GL_TRUE);
    GL(ColorMask)(1, 1, 1, 1);
    GL(Viewport)(0, 0, SIZE, SIZE);
}
static const struct {
    const char *name;
    void (*set)(bool second);
    unsigned hits;   /* of the four draws */
    unsigned copies; /* of constant memory, which all four read then */
} changes[] = {
    {"a texture of the same class", set_texture, 3},
    {"a texture's format", set_format, 2},
    {"a texture's size", set_size, 2}, /* the bias of its coordinates is another */
    {"a texture's filter", set_filter, 2},
    {"a texture's wrap mode", set_wrap, 2},
    {"a size that is no power of two", set_odd_size, 2},
    {"the matrix", set_matrix, 3},
    {"the environment's colour", set_environment, 2},
    {"blending", set_blend, 2},
    {"the blend function", set_blend_function, 2},
    {"the blend colour", set_blend_colour, 2},
    {"the depth function", set_depth_function, 2},
    {"the depth mask", set_depth_mask, 2},
    {"the stencil reference", set_stencil_reference, 2},
    {"the alpha reference", set_alpha_reference, 2},
    {"the colour mask", set_colour_mask, 2},
    {"the culled face", set_culling, 2},
    {"the polygon offset", set_offset, 2},
    {"the viewport", set_viewport, 2},
    {"the scissor", set_scissor, 3},
    {"the framebuffer", set_target, 0},
    {"the program", set_program, 2},
    {"a texture's format under one program", set_form, 2},
    {"a uniform of the fragment program", set_uniform, 2},
    {"a uniform of the vertex program", set_vertex_uniform, 3},
    {"a uniform far back", set_long_uniforms, 0},
    {"the shade model", set_shading, 2},
    {"the front face", set_front, 2},
    {"the logic operation", set_logic, 2},
    {"the depth range", set_depth_range, 2},
    {"the vertex format", set_vertex_format, 2},
    {"the first vertex", set_vertex_offset, 3},
    {"a texture of the second unit", set_second_unit, 3},
    {"a clip plane", set_clip_plane, 2},
    {"the texture's image", set_image, 3},
    {"a clear between the draws", set_clear, 3},
    {"the clear's colour", set_clear_colour, 0},
    {"a uniform that folds only at 0", set_density, 2},
    {"an occlusion query", set_query, 1},
    {"a texture beside a constant table", set_table_texture, 3, 1},
    {"a uniform read at an index", set_indexed_uniform, 2, 2},
};
static unsigned failed;
static void expect(const char *what, unsigned got, unsigned want)
{
    if (got == want)
        return;
    printf("FAILED: %s: %u %s, want %u\n", title, got, what, want);
    failed++;
}
/* The same draws in both rounds. MOVES: a write gives the texture another storage, not the same in
 * both rounds; then a draw has new words where the one without kept draws has them. */
static void compare(unsigned count, bool moves)
{
    for (unsigned i = 0; i < count; i++) {
        struct drawn d[2] = {drawn[0][i], drawn[1][i]};
        bool moved[2] = {false, false};
        for (unsigned k = 0; moves && k < 2; k++) {
            moved[k] = i && memcmp(d[k].pixel.texture, drawn[k][i - 1].pixel.texture,
                                   sizeof(d[k].pixel.texture));
            memset(d[k].pixel.texture, 0, sizeof(d[k].pixel.texture));
            memset(d[k].pixel.texture_bo, 0, sizeof(d[k].pixel.texture_bo));
        }
        if (moved[0] != moved[1] || !same(&d[0], &d[1])) {
            printf("FAILED: %s: draw %u is another one with kept draws\n", title, i);
            failed++;
        }
    }
}
static void one_change(void)
{
    plain();
    begin(false);
    draw();
    end();
    vertices = drawn[1][0].element[0].handle;
    for (unsigned k = 0; k < ARRAY_SIZE(changes); k++) {
        title = changes[k].name;
        plain();
        /* the programs that both states take are compiled and the values' variants made */
        for (unsigned frame = 0; frame < 3; frame++) {
            begin(false);
            for (unsigned i = 0; i < 4; i++)
                changes[k].set(i & 1), draw();
            end();
        }
        unsigned count[2], programs[2];
        for (unsigned kept = 2; kept--;) {
            begin(kept);
            for (unsigned i = 0; i < 4; i++)
                changes[k].set(i & 1), draw();
            end();
            programs[kept] = generic;
            count[kept] = draws; /* of a masked colour also the frame's load */
            expect("draws took a kept one", hits, kept ? changes[k].hits : 0);
            if (kept)
                expect("copies of memory", copies, changes[k].copies);
            expect("draws read memory", readers, changes[k].copies ? 4 : 0);
        }
        expect("draws", count[1], count[0]);
        CHECK(count[0] >= 4);
        compare(count[0], changes[k].set == set_image);
        expect("draws ran the program in place of a variant", programs[1], programs[0]);
    }
    plain();
}
/* Two calls that do not join. */
static void two_draws(void)
{
    for (unsigned i = 0; i < 2; i++) {
        draw();
        (void)ctx(&driver->base);
    }
}
/* Another context moves the texture's storage between two draws that take a kept one: from then on
 * the draws read the new storage, and the frame holds it. */
static void moved_texture(void)
{
    title = "a texture that moves between the draws";
    for (unsigned kept = 2; kept--;) {
        struct poulsback_texture_moves other = {.picture = UINT32_MAX};
        static const GLubyte texels[128 * 64 * 4];
        GLuint name;
        plain();
        begin(kept);
        GL(GenTextures)(1, &name);
        GL(BindTexture)(GL_TEXTURE_2D, name);
        for (int level = 0; level < 8; level++)
            GL(TexImage2D)(GL_TEXTURE_2D, level, GL_RGBA8, 128 >> level, MAX2(64 >> level, 1), 0,
                           GL_RGBA, GL_UNSIGNED_BYTE, texels);
        two_draws();
        struct pipe_resource *r = driver->texture_unit[0].resource;
        const uint32_t before = drawn[side][1].pixel.texture_bo[0];
        CHECK(r && r->width0 == 128 && r->last_level == 7);
        CHECK(!poulsback_resource_texture_move(r, &other, true) && other.bytes);
        two_draws();
        struct poulsback_ws_storage_info storage;
        struct poulsback_ws_image *image;
        CHECK(!poulsback_resource_image_acquire(r, &image) &&
              !poulsback_ws_image_storage_info(image, &storage));
        CHECK(draws == 4 && storage.handle != before);
        bool held = false;
        for (uint32_t i = 0; i < driver->frame_texture_count; i++)
            held |= driver->frame_image[i] == image;
        CHECK(held && !poulsback_ws_image_unref(image));
        for (unsigned i = 0; i < 4; i++) {
            const struct poulsback_frame_fragment *p = &drawn[side][i].pixel;
            const struct poulsback_frame_fragment *as = &drawn[side][i & 2].pixel;
            CHECK(p->texture_bo_count == 1);
            expect("is the storage read", p->texture_bo[0], i < 2 ? before : storage.handle);
            CHECK(!memcmp(p->texture, as->texture, sizeof(p->texture)));
        }
        expect("draws took a kept one", hits, kept ? 3 : 0);
        end();
        GL(DeleteTextures)(1, &name);
    }
    compare(4, true);
    plain();
}
/* Nothing is kept over a frame. */
static void frames(void)
{
    title = "the next frame";
    begin(true);
    draw();
    GL(Flush)();
    GL(Clear)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    draw();
    end();
    CHECK(draws == 2);
    expect("draws took a kept one", hits, 0);
}
/* A capture that ends the frame, as one of a texture that this frame has drawn to does, after the kept
 * draw was found: the draw is the next frame's and reads that frame's copy of its memory. */
static void frame_ended_by_capture(void)
{
    title = "a frame that the capture ends";
    for (unsigned p = 5; p < 7; p++) {
        GL(UseProgram)(program[p]);
        begin(true);
        draw();
        (void)ctx(&driver->base);
        const uint64_t frame = poulsback_ws_render_frame_sequence(driver->render);
        CHECK(stores == 1 && copies == 1);
        ends_frame = true;
        draw();
        (void)ctx(&driver->base);
        CHECK(!ends_frame && frame != poulsback_ws_render_frame_sequence(driver->render));
        expect("draws took a kept one", hits, 0);
        expect("copies of memory", copies, 2);
        end();
    }
    plain();
}
/* A kept draw whose program has linked so many others since that its own forms went: a state with
 * other factors each needs another fragment form, other elements another vertex form. The draws in
 * between write stencil, so none of them is kept and the first stays. */
static void forms(bool vertex)
{
    static const GLenum factor[] = {GL_ONE,       GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA,
                                    GL_DST_COLOR, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA};
    title = vertex ? "a vertex form pushed out" : "a fragment form pushed out";
    GL(UseProgram)(program[1]);
    begin(true);
    draw();
    GL(Enable)(GL_STENCIL_TEST);
    GL(StencilFunc)(GL_ALWAYS, 1, 255);
    GL(StencilOp)(GL_KEEP, GL_KEEP, GL_REPLACE);
    for (unsigned i = 0; i < 25; i++) {
        if (vertex) {
            GL(VertexPointer)(2 + i % 3, GL_FLOAT, 5 * sizeof(GLfloat), NULL);
            GL(TexCoordPointer)(1 + i / 3 % 4, GL_FLOAT, 5 * sizeof(GLfloat), NULL);
        } else {
            GL(Enable)(GL_BLEND);
            GL(BlendFunc)(factor[i % 5], factor[1 + i / 5]);
        }
        draw();
    }
    plain();
    GL(StencilOp)(GL_KEEP, GL_KEEP, GL_KEEP);
    GL(UseProgram)(program[1]);
    driver->kept.pause = driver->kept.missed = 0;
    draw();
    end();
    CHECK(draws == 27 && stores == 2);
    expect("draws took a kept one", hits, 0);
    const struct drawn *a = &drawn[0][0], *b = &drawn[0][26];
    CHECK(vertex ? a->vertex_program != b->vertex_program : a->pixel.id != b->pixel.id);
    plain();
}
/* As many states in turn as are kept, and one more: the longest unused goes first. */
static void turns(void)
{
    static const GLenum function[] = {GL_LEQUAL, GL_GEQUAL, GL_ALWAYS, GL_EQUAL, GL_LESS};
    title = "states in turn";
    STATIC_ASSERT(ARRAY_SIZE(function) == POULSBACK_KEPT_DRAWS + 1);
    for (unsigned states = POULSBACK_KEPT_DRAWS; states <= POULSBACK_KEPT_DRAWS + 1; states++) {
        begin(true);
        for (unsigned i = 0; i < 3 * states; i++)
            GL(DepthFunc)(function[i % states]), draw();
        end();
        CHECK(draws == 3 * states);
        expect("draws took a kept one", hits, states > POULSBACK_KEPT_DRAWS ? 0 : 2 * states);
    }
    plain();
}
/* Draws with a new uniform each stop searching, and soon after they repeat one searches again. */
static void pause_(void)
{
    title = "a new uniform in every draw";
    GL(UseProgram)(program[0]);
    begin(true);
    for (unsigned i = 0; i < 100; i++)
        GL(Uniform4f)(tint, (float)i / 128.0f, 0.5f, 0.5f, 1), draw();
    GL(Flush)();
    /* 16 searches, 16 calls without, 5 searches, 32 without, 5 searches and 26 of 64 without */
    expect("draws were stored", stores, 26);
    expect("draws took a kept one", hits, 0);
    CHECK(driver->kept.pause == 38 && driver->kept.rest == 64);
    end();
    begin(true);
    driver->kept.pause = 10;
    for (unsigned i = 0; i < 20; i++)
        bind(i & 1), draw();
    end();
    expect("draws after a pause took a kept one", hits, 9);
    plain();
}

static GLuint link_program(const char *fragment_text)
{
    static const char *const vertex_text = "uniform vec4 place;\n"
                                           "void main() {\n"
                                           "    gl_Position = gl_Vertex + place;\n"
                                           "    gl_TexCoord[0] = gl_MultiTexCoord0;\n"
                                           "}\n";
    const GLuint p = GL(CreateProgram)();
    GLint linked = 0;
    for (unsigned i = 0; i < 2; i++) {
        const GLuint s = GL(CreateShader)(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        GL(ShaderSource)(s, 1, i ? &fragment_text : &vertex_text, NULL);
        GL(CompileShader)(s);
        GL(AttachShader)(p, s);
    }
    GL(LinkProgram)(p);
    GL(GetProgramiv)(p, GL_LINK_STATUS, &linked);
    CHECK(linked);
    return p;
}
static void setup(void)
{
    static const GLfloat vertex[8][5] = {{-1, -1, 0, 0, 0}, {1, -1, 0, 1, 0}, {-1, 1, 0, 0, 1},
                                         {1, 1, 0, 1, 1},   {-1, 1, 0, 0, 1}, {1, -1, 0, 1, 0}};
    static GLubyte pixels[SIZE * SIZE * 4];
    GLuint buffer, depth;
    memset(pixels, 77, sizeof(pixels));
    for (unsigned i = 0; i < 2; i++) {
        gl_target(SIZE);
        GL(GenRenderbuffers)(1, &depth);
        GL(BindRenderbuffer)(GL_RENDERBUFFER, depth);
        GL(RenderbufferStorage)(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, SIZE, SIZE);
        GL(FramebufferRenderbuffer)(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                                    depth);
        CHECK(GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
        GL(GetIntegerv)(GL_FRAMEBUFFER_BINDING, (GLint *)&framebuffer[i]);
    }
    GL(GenTextures)(TEXTURES, texture);
    for (unsigned i = 0; i < TEXTURES; i++) {
        bind(i);
        GL(TexImage2D)(GL_TEXTURE_2D, 0, i == 2 || i == 8 ? GL_LUMINANCE8 : GL_RGBA8, width[i],
                       width[i], 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                          i == 4 || i == 8 ? GL_NEAREST : GL_LINEAR);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
                          i == 4 || i == 8 ? GL_NEAREST : GL_LINEAR);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, i == 5 ? GL_REPEAT : GL_CLAMP_TO_EDGE);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, i == 5 ? GL_REPEAT : GL_CLAMP_TO_EDGE);
    }
    GL(GenBuffers)(1, &buffer);
    GL(BindBuffer)(GL_ARRAY_BUFFER, buffer);
    GL(BufferData)(GL_ARRAY_BUFFER, sizeof(vertex), vertex, GL_STATIC_DRAW);
    GL(VertexPointer)(3, GL_FLOAT, sizeof(vertex[0]), NULL);
    GL(TexCoordPointer)(2, GL_FLOAT, sizeof(vertex[0]), (void *)(3 * sizeof(GLfloat)));
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(EnableClientState)(GL_TEXTURE_COORD_ARRAY);
    GL(Enable)(GL_TEXTURE_2D);
    program[0] = link_program("uniform sampler2D image;\n"
                              "uniform vec4 tint;\n"
                              "void main() {\n"
                              "    gl_FragColor = tint * texture2D(image, gl_TexCoord[0].st);\n"
                              "}\n");
    program[1] = link_program("uniform sampler2D image;\n"
                              "void main() {\n"
                              "    gl_FragColor = texture2D(image, gl_TexCoord[0].st).bgra;\n"
                              "}\n");
    program[2] =
        link_program("uniform vec4 first[16], last;\n"
                     "void main() {\n"
                     "    vec4 sum = last;\n"
                     "    for (int i = 0; i < 16; i++) sum += first[i] * gl_TexCoord[0].s;\n"
                     "    gl_FragColor = sum;\n"
                     "}\n");
    last = GL(GetUniformLocation)(program[2], "last");
    program[3] = link_program("uniform sampler2D image, light;\n"
                              "void main() {\n"
                              "    gl_FragColor = texture2D(image, gl_TexCoord[0].st) *\n"
                              "                   texture2D(light, gl_TexCoord[0].st);\n"
                              "}\n");
    GL(UseProgram)(program[3]);
    GL(Uniform1i)(GL(GetUniformLocation)(program[3], "light"), 1);
    program[4] = link_program("uniform sampler2D image;\n"
                              "uniform float density;\n"
                              "void main() {\n"
                              "    vec4 c = texture2D(image, gl_TexCoord[0].st);\n"
                              "    gl_FragColor = density > 0.0 ? c.bgra * density : c;\n"
                              "}\n");
    density = GL(GetUniformLocation)(program[4], "density");
    program[5] =
        link_program("#version 120\n"
                     "uniform sampler2D image;\n"
                     "void main() {\n"
                     "    int table[12] = int[12](1, 9, 8, 7, 6, 5, 4, 3, 2, 1, 2, 3);\n"
                     "    vec2 at = gl_TexCoord[0].st;\n"
                     "    gl_FragColor = texture2D(image, at) * 0.1 *\n"
                     "                   float(table[int(clamp(at.s, 0.0, 1.0) * 11.0)]);\n"
                     "}\n");
    program[6] = link_program("uniform vec4 shades[12];\n"
                              "void main() {\n"
                              "    float at = clamp(gl_TexCoord[0].s, 0.0, 1.0);\n"
                              "    gl_FragColor = shades[int(at * 11.0)];\n"
                              "}\n");
    shades = GL(GetUniformLocation)(program[6], "shades");
    GL(GenQueries)(1, &query);
    tint = GL(GetUniformLocation)(program[0], "tint");
    place = GL(GetUniformLocation)(program[0], "place");
    CHECK(tint >= 0 && place >= 0 && last >= 0 && density >= 0 && shades >= 0 &&
          GL(GetError)() == GL_NO_ERROR);
}

int main(void)
{
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_frontend_screen frontend = {
        .screen = poulsback_drm_screen_create(captable_device(), NULL)};
    CHECK(frontend.screen);
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    driver = (struct poulsback_context *)st->pipe;
    setup();
    one_change();
    moved_texture();
    frames();
    frame_ended_by_capture();
    forms(false);
    forms(true);
    turns();
    pause_();
    CHECK(st_api_make_current(NULL, NULL, NULL));
    st_destroy_context(st);
    st_screen_destroy(&frontend);
    frontend.screen->destroy(frontend.screen);
    printf("poulsback-kept-draws: %s\n", failed ? "FAILED" : "PASS");
    return failed != 0;
}

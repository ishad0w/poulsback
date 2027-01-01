// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What a context's draws hand down to its render, on contexts of the published screen over the
 * capability table's kernel (test_captable_kernel.c), with nothing between them replaced:
 *
 * - A draw whose faces have different polygon modes, one of them with an offset, enters the frame
 *   as two draws for each triangle in turn, front and back, each what a draw of that face alone is.
 * - A vertex and a fragment program that need more than their temporaries each read the address of
 *   the scratch area that the frame gave their own stage, in both faces of such a pair too.
 * - Only draws whose pixel program chains its colour word are counted as such, a pair as two.
 * - A wide window's depth that another context drew into since is lost to this one, and only that
 *   depth.
 * - A whole depth and stencil clear of a wide window reaches each stage origin that is drawn at
 *   later, once and before the draw.
 * - A rectangle wider than the stage is drawn in tiles only where its corners' values say all of
 *   it: under the program's own w, with no clamped or flat-shaded colour that differs.
 *
 * usage: poulsback-context-draws */
#include "poulsback_context_private.h"
#include "poulsback_public.h"
#include "test_captable.h"
#include "compiler/glsl_types.h"
#include "tgsi/tgsi_text.h"
#include <sys/wait.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

/* The draws that the writer took since the last reset, in order. */
struct taken {
    uint32_t cull, isp_groups, isp[6], constants[SGX535_VERTEX_CONSTANTS], constant_count;
    uint32_t fragment_constants[256], fragment_constant_count;
    uint64_t index_address;
    uint32_t count;
};
static struct taken taken[8];
static unsigned takes, pairs;
static void take(const struct poulsback_frame_shape *shape,
                 const struct poulsback_frame_gpu_draw *draw)
{
    CHECK(takes < ARRAY_SIZE(taken) && draw->fragment);
    const struct poulsback_frame_fragment *f = draw->fragment;
    struct taken *t = &taken[takes++];
    *t = (struct taken){.cull = shape->cull,
                        .isp_groups = f->isp_groups,
                        .constant_count = draw->constant_count,
                        .fragment_constant_count = f->constant_count,
                        .index_address = draw->index_address,
                        .count = draw->count};
    CHECK(t->constant_count <= ARRAY_SIZE(t->constants) &&
          t->fragment_constant_count <= ARRAY_SIZE(t->fragment_constants));
    memcpy(t->isp, f->isp, sizeof(t->isp));
    memcpy(t->constants, draw->constants, t->constant_count * 4u);
    if (t->fragment_constant_count)
        memcpy(t->fragment_constants, f->constants, t->fragment_constant_count * 4u);
}
int __real_poulsback_frame_draw_gpu(struct poulsback_frame_writer *,
                                    const struct poulsback_frame_shape *,
                                    const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_frame_draw_gpu(struct poulsback_frame_writer *,
                                    const struct poulsback_frame_shape *,
                                    const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_frame_draw_gpu(struct poulsback_frame_writer *w,
                                    const struct poulsback_frame_shape *shape,
                                    const struct poulsback_frame_gpu_draw *draw)
{
    const int e = __real_poulsback_frame_draw_gpu(w, shape, draw);
    if (!e)
        take(shape, draw);
    return e;
}
int __real_poulsback_frame_draw_gpu_pair(struct poulsback_frame_writer *,
                                         const struct poulsback_frame_shape *const[2],
                                         const struct poulsback_frame_gpu_draw[2]);
int __wrap_poulsback_frame_draw_gpu_pair(struct poulsback_frame_writer *,
                                         const struct poulsback_frame_shape *const[2],
                                         const struct poulsback_frame_gpu_draw[2]);
int __wrap_poulsback_frame_draw_gpu_pair(struct poulsback_frame_writer *w,
                                         const struct poulsback_frame_shape *const shape[2],
                                         const struct poulsback_frame_gpu_draw draw[2])
{
    const uint32_t before = poulsback_frame_draws(w);
    const int e = __real_poulsback_frame_draw_gpu_pair(w, shape, draw);
    if (!e) {
        CHECK(poulsback_frame_draws(w) == before + 2u);
        pairs++;
        take(shape[0], &draw[0]);
        take(shape[1], &draw[1]);
    }
    return e;
}
/* The draw's own objects that the writer took since the last reset: the clears' rectangles. */
static struct {
    float corner[2][2], z[2]; /* the lowest and the highest */
    uint32_t isp_groups, isp[6];
    unsigned before; /* the draws taken before it */
} objects[8];
static unsigned object_count;
int __real_poulsback_frame_draw(struct poulsback_frame_writer *,
                                const struct poulsback_frame_shape *,
                                const struct poulsback_frame_vertices *);
int __wrap_poulsback_frame_draw(struct poulsback_frame_writer *,
                                const struct poulsback_frame_shape *,
                                const struct poulsback_frame_vertices *);
int __wrap_poulsback_frame_draw(struct poulsback_frame_writer *w,
                                const struct poulsback_frame_shape *shape,
                                const struct poulsback_frame_vertices *vertices)
{
    const int e = __real_poulsback_frame_draw(w, shape, vertices);
    if (e)
        return e;
    CHECK(object_count < ARRAY_SIZE(objects) && vertices->count);
    __typeof__(&objects[0]) o = &objects[object_count++];
    memset(o, 0, sizeof(*o));
    for (uint32_t k = 0; k < vertices->count; k++) {
        float v[4];
        memcpy(v, vertices->clip + 4u * k, sizeof(v));
        for (unsigned a = 0; a < 2; a++) {
            o->corner[0][a] = k ? MIN2(o->corner[0][a], v[a]) : v[a];
            o->corner[1][a] = k ? MAX2(o->corner[1][a], v[a]) : v[a];
        }
        o->z[0] = k ? MIN2(o->z[0], v[2]) : v[2];
        o->z[1] = k ? MAX2(o->z[1], v[2]) : v[2];
    }
    o->before = takes;
    o->isp_groups = vertices->isp_groups;
    if (vertices->isp_groups)
        memcpy(o->isp, vertices->isp, sizeof(o->isp));
    return 0;
}
/* The scratch areas the engine gave since the last reset. */
static struct {
    enum poulsback_local_stage stage;
    uint32_t stride, bytes;
    uint64_t address;
} areas[8];
static unsigned area_count;
int __real_poulsback_engine_local(struct poulsback_engine *, enum poulsback_local_stage,
                                  uint32_t stride, uint32_t bytes, uint64_t *address);
int __wrap_poulsback_engine_local(struct poulsback_engine *, enum poulsback_local_stage,
                                  uint32_t stride, uint32_t bytes, uint64_t *address);
int __wrap_poulsback_engine_local(struct poulsback_engine *e, enum poulsback_local_stage stage,
                                  uint32_t stride, uint32_t bytes, uint64_t *address)
{
    const int status = __real_poulsback_engine_local(e, stage, stride, bytes, address);
    CHECK(!status && area_count < ARRAY_SIZE(areas));
    areas[area_count].stage = stage;
    areas[area_count].stride = stride;
    areas[area_count].bytes = bytes;
    areas[area_count++].address = *address;
    return status;
}
static char skipped[128];
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *why);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *why);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    snprintf(skipped, sizeof(skipped), "%s", why ? why : "no reason");
    __real_poulsback_metrics_skipped(what, why);
}

/* The contexts and images of the open screen, gone with it (screen_closed). */
static struct pipe_context *made_context[8];
static struct pipe_resource *made_image[8];
static unsigned contexts_made, images_made;
static void *program(struct pipe_context *p, bool vertex, const char *text)
{
    struct tgsi_token tokens[2048];
    CHECK(tgsi_text_translate(text, tokens, ARRAY_SIZE(tokens)));
    const struct pipe_shader_state s = {.type = PIPE_SHADER_IR_TGSI, .tokens = tokens};
    void *made = vertex ? p->create_vs_state(p, &s) : p->create_fs_state(p, &s);
    CHECK(made);
    return made;
}
static struct pipe_resource *image(struct pipe_screen *screen, enum pipe_format format,
                                   unsigned bind, unsigned width, unsigned height)
{
    struct pipe_resource *r =
        screen->resource_create(screen, &(struct pipe_resource){.target = PIPE_TEXTURE_2D,
                                                                .format = format,
                                                                .width0 = width,
                                                                .height0 = (uint16_t)height,
                                                                .depth0 = 1,
                                                                .array_size = 1,
                                                                .bind = bind});
    CHECK(r && images_made < ARRAY_SIZE(made_image));
    return made_image[images_made++] = r;
}
static struct pipe_screen *screen_made(void)
{
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    return screen;
}
/* No BO of the screen's contexts and images stays in the kernel. */
static void screen_closed(struct pipe_screen *screen)
{
    while (contexts_made) {
        struct pipe_context *p = made_context[--contexts_made];
        p->destroy(p);
    }
    while (images_made)
        pipe_resource_reference(&made_image[--images_made], NULL);
    screen->destroy(screen);
    CHECK(!captable_held());
}
/* P's viewport over WIDTH x HEIGHT pixels from column LEFT, rows upwards. */
static void view_at(struct pipe_context *p, unsigned left, unsigned width, unsigned height)
{
    const float x = (float)width / 2, y = (float)height / 2;
    p->set_viewport_states(
        p, 0, 1,
        &(struct pipe_viewport_state){.scale = {x, -y, 0.5f},
                                      .translate = {(float)left + x, y, 0.5f},
                                      .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
                                      .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z,
                                      .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W});
}
static void view(struct pipe_context *p, unsigned width, unsigned height)
{
    view_at(p, 0, width, height);
}
/* A context that draws three vec4 of position and one attribute each into COLOUR, and DEPTH if
 * any, as into a window (its rows run upwards), with VS and FS. */
static struct pipe_context *context_made(struct pipe_screen *screen, struct pipe_resource *colour,
                                         struct pipe_resource *depth, const char *vs,
                                         const char *fs)
{
    struct pipe_context *p = screen->context_create(screen, NULL, 0);
    CHECK(p && contexts_made < ARRAY_SIZE(made_context));
    made_context[contexts_made++] = p;
    const struct pipe_blend_state blend = {.rt[0].colormask = PIPE_MASK_RGBA};
    const struct pipe_depth_stencil_alpha_state z = {.depth_enabled = depth != NULL,
                                                     .depth_writemask = depth != NULL,
                                                     .depth_func = PIPE_FUNC_LEQUAL};
    const struct pipe_vertex_element e[2] = {
        {.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32},
        {.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32, .src_offset = 16}};
    struct pipe_framebuffer_state fb = {
        .width = colour->width0, .height = colour->height0, .nr_cbufs = 1};
    fb.cbufs[0].texture = colour;
    fb.cbufs[0].format = colour->format;
    if (depth) {
        fb.zsbuf.texture = depth;
        fb.zsbuf.format = depth->format;
    }
    p->bind_blend_state(p, p->create_blend_state(p, &blend));
    p->bind_depth_stencil_alpha_state(p, p->create_depth_stencil_alpha_state(p, &z));
    p->bind_vertex_elements_state(p, p->create_vertex_elements_state(p, 2, e));
    p->bind_vs_state(p, program(p, true, vs));
    p->bind_fs_state(p, program(p, false, fs));
    p->set_framebuffer_state(p, &fb);
    view(p, colour->width0, colour->height0);
    p->set_sample_mask(p, UINT_MAX);
    return p;
}
/* COUNT of V, two vec4 each, as MODE under CULL with the faces' polygon modes, fills with an
 * offset, FLAT or smooth; its frame is submitted and TAKEN holds what the writer took. */
static void drawn(struct pipe_context *p, enum mesa_prim mode, const float (*v)[8], unsigned count,
                  bool flat, unsigned cull, unsigned front, unsigned back)
{
    const struct pipe_rasterizer_state r = {.flatshade = flat,
                                            .front_ccw = 1,
                                            .cull_face = cull,
                                            .fill_front = front,
                                            .fill_back = back,
                                            .offset_tri = 1,
                                            .offset_units = 1,
                                            .offset_scale = 1,
                                            .half_pixel_center = 1,
                                            .bottom_edge_rule = 1,
                                            .depth_clip_near = 1,
                                            .depth_clip_far = 1,
                                            .clamp_vertex_color = 1,
                                            .line_width = 1,
                                            .point_size = 1};
    takes = pairs = area_count = object_count = 0;
    skipped[0] = 0;
    p->bind_rasterizer_state(p, p->create_rasterizer_state(p, &r));
    p->set_vertex_buffers(p, 1,
                          &(struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = v});
    p->draw_vbo(
        p, &(struct pipe_draw_info){.mode = mode, .instance_count = 1, .max_index = count - 1u}, 0,
        NULL, &(struct pipe_draw_start_count_bias){.count = count}, 1);
    p->flush(p, NULL, 0);
    CHECK(!((const struct poulsback_context *)p)->error);
}
static void triangle(struct pipe_context *p, unsigned cull, unsigned front, unsigned back)
{
    static const float v[3][8] = {{-0.5f, -0.5f, 0, 1, 0, 0, 0, 1},
                                  {0.5f, -0.5f, 0, 1, 1, 0, 0, 1},
                                  {0, 0.5f, 0, 1, 0, 1, 0, 1}};
    drawn(p, MESA_PRIM_TRIANGLES, v, 3, false, cull, front, back);
}
static void filled(struct pipe_context *p)
{
    triangle(p, PIPE_FACE_NONE, PIPE_POLYGON_MODE_FILL, PIPE_POLYGON_MODE_FILL);
}

#define WINDOW (PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW)
#define POSITION_VS                                                                                \
    "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\nDCL OUT[1], COLOR\n"                        \
    "MOV OUT[0], IN[0]\nMOV OUT[1], IN[1]\nEND\n"
#define COLOUR_FS "FRAG\nDCL IN[0], COLOR, PERSPECTIVE\nDCL OUT[0], COLOR\nMOV OUT[0], IN[0]\nEND\n"

/* Two triangles drawn as pairs: each of them its front and then its back before the next, a pair's
 * faces from one list. A face has the cull and the ISP words of a draw that has this face alone. */
static void face_pair(void)
{
    enum { FILL = PIPE_POLYGON_MODE_FILL, LINE = PIPE_POLYGON_MODE_LINE };
    static const float two[6][8] = {
        {-0.5f, -0.5f, 0, 1, 0, 0, 0, 1}, {0, -0.5f, 0, 1, 1, 0, 0, 1},
        {-0.5f, 0.5f, 0, 1, 0, 1, 0, 1},  {0.5f, -0.5f, 0, 1, 0, 0, 0, 1},
        {0.5f, 0.5f, 0, 1, 1, 0, 0, 1},   {0, 0.5f, 0, 1, 0, 1, 0, 1}};
    struct pipe_screen *screen = screen_made();
    struct pipe_resource *colour = image(screen, PIPE_FORMAT_B8G8R8A8_UNORM, WINDOW, 64, 64);
    struct pipe_resource *depth =
        image(screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_BIND_DEPTH_STENCIL, 64, 64);
    struct pipe_context *p = context_made(screen, colour, depth, POSITION_VS, COLOUR_FS);
    for (unsigned k = 0; k < 2; k++) {
        const unsigned mode[2] = {k ? FILL : LINE, k ? LINE : FILL};
        struct taken alone[2];
        for (unsigned face = 0; face < 2; face++) {
            drawn(p, MESA_PRIM_TRIANGLES, two, 6, false, face ? PIPE_FACE_FRONT : PIPE_FACE_BACK,
                  mode[face], mode[face]);
            CHECK(takes == 1 && !pairs);
            alone[face] = taken[0];
        }
        CHECK(alone[0].cull != alone[1].cull);
        CHECK(memcmp(alone[0].isp, alone[1].isp, sizeof(alone[0].isp)));
        captable_kernel.submits = 0;
        drawn(p, MESA_PRIM_TRIANGLES, two, 6, false, PIPE_FACE_NONE, mode[0], mode[1]);
        CHECK(!skipped[0] && takes == 4 && pairs == 2 && captable_kernel.submits);
        for (unsigned n = 0; n < takes; n++) {
            const struct taken *face = &alone[n % 2];
            CHECK(taken[n].cull == face->cull && taken[n].isp_groups == face->isp_groups &&
                  !memcmp(taken[n].isp, face->isp, sizeof(face->isp)));
        }
        for (unsigned n = 0; n < takes; n += 2)
            CHECK(taken[n].index_address && taken[n].count &&
                  taken[n].index_address == taken[n + 1].index_address &&
                  taken[n].count == taken[n + 1].count);
        CHECK(taken[0].index_address != taken[2].index_address && taken[0].count == taken[2].count);
    }
    screen_closed(screen);
}

/* A program of HEAD and BODY whose OUT is the one that IN's x names of an array of ARRAY vec4, each
 * made of the one before it and IN: more than the temporaries hold. The vertex backend keeps the
 * array in the scratch area, the fragment backend the values that do not fit. */
#define ARRAY 24
static void array_program(char text[4096], const char *head, const char *body, const char *in,
                          const char *out)
{
    int n = snprintf(text, 4096,
                     "%sDCL TEMP[0..%u], ARRAY(1), LOCAL\nDCL ADDR[0]\n%sMOV TEMP[0](1), %s\n",
                     head, ARRAY - 1, body, in);
    for (unsigned k = 1; k < ARRAY; k++) {
        CHECK(n > 0 && n < 4096);
        n += snprintf(text + n, 4096 - (size_t)n, "MAD TEMP[%u](1), TEMP[%u](1).yzwx, %s, %s\n", k,
                      k - 1, in, in);
    }
    CHECK(n > 0 && n < 4096);
    n += snprintf(text + n, 4096 - (size_t)n,
                  "ARL ADDR[0].x, %s.xxxx\nMOV %s, TEMP[ADDR[0].x](1)\nEND\n", in, out);
    CHECK(n < 4096);
}

/* How often WORD is among COUNT constants. */
static unsigned times(const uint32_t *constants, uint32_t count, uint64_t word)
{
    unsigned n = 0;
    for (uint32_t k = 0; k < count; k++)
        n += constants[k] == word;
    return n;
}
/* The first COUNT draws' fragment constants hold the fragment area's address alone. */
static void fragment_area(unsigned count)
{
    for (unsigned k = 0; k < count; k++) {
        const struct taken *t = &taken[k];
        CHECK(times(t->fragment_constants, t->fragment_constant_count, areas[1].address) == 1 &&
              !times(t->fragment_constants, t->fragment_constant_count, areas[0].address));
    }
}
/* Each stage gets an area of its own, and its constants hold that area's address, not the other's. */
static void scratch_areas(void)
{
    char vs[4096], fs[4096];
    array_program(vs, "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\nDCL OUT[1], GENERIC[0]\n",
                  "MOV OUT[0], IN[0]\n", "IN[1]", "OUT[1]");
    array_program(fs, "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\n", "", "IN[0]",
                  "OUT[0]");
    struct pipe_screen *screen = screen_made();
    struct pipe_resource *colour = image(screen, PIPE_FORMAT_B8G8R8A8_UNORM, WINDOW, 64, 64);
    struct pipe_context *p = context_made(screen, colour, NULL, vs, fs);
    filled(p);
    CHECK(!skipped[0] && takes == 1 && area_count == 2);
    CHECK(areas[0].stage == POULSBACK_LOCAL_VERTEX && areas[1].stage == POULSBACK_LOCAL_FRAGMENT);
    CHECK(areas[0].stride == ARRAY * 16u && areas[1].stride);
    for (unsigned k = 0; k < 2; k++)
        CHECK(areas[k].address &&
              areas[k].bytes >= (2u * SGX535_USE_LOCAL_PIPE_INSTANCES - 1u) * areas[k].stride &&
              !(areas[k].address & 15u));
    CHECK(areas[0].address + areas[0].bytes <= areas[1].address ||
          areas[1].address + areas[1].bytes <= areas[0].address);
    CHECK(times(taken[0].constants, taken[0].constant_count, areas[0].address) == 1 &&
          !times(taken[0].constants, taken[0].constant_count, areas[1].address));
    fragment_area(1);
    /* a pair, whose areas come after both faces' state: the first draw of its programs, as a
     * later one finds the address of the draw before */
    p = context_made(screen, colour, NULL, vs, fs);
    triangle(p, PIPE_FACE_NONE, PIPE_POLYGON_MODE_LINE, PIPE_POLYGON_MODE_FILL);
    CHECK(!skipped[0] && takes == 2 && pairs == 1 && area_count == 2);
    CHECK(areas[1].stage == POULSBACK_LOCAL_FRAGMENT && areas[1].address);
    fragment_area(2);
    screen_closed(screen);
}

/* The number of KEY in the last sample that the run metrics wrote for SCREEN. */
static unsigned long counted(struct pipe_screen *screen, const char *file, const char *key)
{
    char *line = NULL, *at = NULL;
    size_t room = 0;
    unsigned long n = 0;
    poulsback_metrics_sample(screen);
    FILE *f = fopen(file, "r");
    CHECK(f);
    while (getline(&line, &room, f) > 0) {
        at = strstr(line, key);
        CHECK(at);
        n = strtoul(at + strlen(key), NULL, 10);
    }
    CHECK(at && !fclose(f));
    free(line);
    return n;
}
/* Quake 3's lightmapped surface, a texel times COL0 times another texel, chains its colour word;
 * the colour alone does not. In a child: the metrics' file is opened once a process. */
static void chained_draws(void)
{
    static const char lightmapped[] =
        "FRAG\nDCL IN[0], COLOR, PERSPECTIVE\nDCL IN[1], TEXCOORD[0], PERSPECTIVE\n"
        "DCL IN[2], TEXCOORD[1], PERSPECTIVE\n"
        "DCL OUT[0], COLOR\nDCL SAMP[0]\nDCL SAMP[1]\nDCL SVIEW[0], 2D, FLOAT\n"
        "DCL SVIEW[1], 2D, FLOAT\nDCL TEMP[0..1]\nTEX TEMP[0], IN[1], SAMP[0], 2D\n"
        "TEX TEMP[1], IN[2], SAMP[1], 2D\nMUL TEMP[0], TEMP[0], IN[0]\n"
        "MUL OUT[0], TEMP[0], TEMP[1]\nEND\n";
    static const char textured_vs[] =
        "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\nDCL OUT[1], COLOR\n"
        "DCL OUT[2], TEXCOORD[0]\nDCL OUT[3], TEXCOORD[1]\nMOV OUT[0], IN[0]\nMOV OUT[1], IN[1]\n"
        "MOV OUT[2], IN[1]\nMOV OUT[3], IN[1]\nEND\n";
    static const char key[] = "\"colour_chained_draws\":";
    char directory[] = "/tmp/poulsback-context-draws-XXXXXX", base[64], file[96];
    int status;
    CHECK(mkdtemp(directory));
    snprintf(base, sizeof(base), "%s/metrics", directory);
    fflush(NULL);
    const pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        CHECK(!setenv("POULSBACK_METRICS", base, 1));
        snprintf(file, sizeof(file), "%s.%ld", base, (long)getpid());
        struct pipe_screen *screen = screen_made();
        struct pipe_resource *colour = image(screen, PIPE_FORMAT_B8G8R8A8_UNORM, WINDOW, 64, 64);
        struct pipe_context *p = context_made(screen, colour, NULL, POSITION_VS, COLOUR_FS);
        filled(p);
        CHECK(takes == 1 && counted(screen, file, key) == 0);
        p = context_made(screen, colour, NULL, textured_vs, lightmapped);
        struct pipe_resource *texture =
            image(screen, PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_BIND_SAMPLER_VIEW, 32, 32);
        const struct pipe_sampler_state sampler = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .wrap_r = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                                   .min_mip_filter = PIPE_TEX_MIPFILTER_NONE};
        const struct pipe_sampler_view view = {.target = PIPE_TEXTURE_2D,
                                               .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                               .swizzle_r = PIPE_SWIZZLE_X,
                                               .swizzle_g = PIPE_SWIZZLE_Y,
                                               .swizzle_b = PIPE_SWIZZLE_Z,
                                               .swizzle_a = PIPE_SWIZZLE_W};
        void *samplers[2];
        struct pipe_sampler_view *views[2];
        for (unsigned k = 0; k < 2; k++) {
            samplers[k] = p->create_sampler_state(p, &sampler);
            views[k] = p->create_sampler_view(p, texture, &view);
            CHECK(samplers[k] && views[k]);
        }
        p->bind_sampler_states(p, MESA_SHADER_FRAGMENT, 0, 2, samplers);
        p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 2, 0, views);
        filled(p);
        CHECK(!skipped[0] && takes == 1 && counted(screen, file, key) == 1);
        triangle(p, PIPE_FACE_NONE, PIPE_POLYGON_MODE_LINE, PIPE_POLYGON_MODE_FILL);
        CHECK(!skipped[0] && pairs == 1 && counted(screen, file, key) == 3);
        for (unsigned k = 0; k < 2; k++)
            p->sampler_view_release(p, views[k]);
        screen_closed(screen);
        exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child);
    snprintf(file, sizeof(file), "%s.%ld", base, (long)child);
    /* the folder goes whatever the child did; one that failed early wrote no file */
    const int file_left = unlink(file), folder_left = rmdir(directory);
    CHECK(WIFEXITED(status) && !WEXITSTATUS(status) && !file_left && !folder_left);
}

/* Two contexts on one window past 2048 columns, whose depth each keeps in planes of its own. */
static void wide_depths(void)
{
    static const char lost[] = "depth drawn at a wide stage origin no longer held";
    struct pipe_screen *screen = screen_made();
    struct pipe_resource *window = image(screen, PIPE_FORMAT_B8G8R8A8_UNORM, WINDOW, 2944, 1080);
    struct pipe_resource *depth[2];
    for (unsigned k = 0; k < 2; k++)
        depth[k] =
            image(screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_BIND_DEPTH_STENCIL, 2944, 1080);
    const union pipe_color_union black = {.f = {0, 0, 0, 1}};
    const unsigned all = PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTHSTENCIL;
    struct pipe_context *p = context_made(screen, window, depth[0], POSITION_VS, COLOUR_FS);
    struct pipe_context *other = context_made(screen, window, depth[1], POSITION_VS, COLOUR_FS);
    struct pipe_context *same = context_made(screen, window, depth[0], POSITION_VS, COLOUR_FS);
    view(p, 1024, 768);
    view(other, 1024, 768);
    view(same, 1024, 768);
    p->clear(p, all, PIPE_MASK_RGBA, 0xff, NULL, &black, 1.0, 0);
    filled(p);
    CHECK(!skipped[0] && takes);
    /* a draw into another window's depth takes nothing away */
    other->clear(other, all, PIPE_MASK_RGBA, 0xff, NULL, &black, 1.0, 0);
    filled(other);
    CHECK(!skipped[0] && takes);
    filled(p);
    CHECK(!skipped[0] && takes);
    /* one into the same depth takes it whole, until the next whole clear */
    same->clear(same, all, PIPE_MASK_RGBA, 0xff, NULL, &black, 1.0, 0);
    filled(same);
    CHECK(!skipped[0] && takes);
    filled(p);
    CHECK(!strcmp(skipped, lost) && !takes);
    p->clear(p, all, PIPE_MASK_RGBA, 0xff, NULL, &black, 1.0, 0);
    filled(p);
    CHECK(!skipped[0] && takes);
    filled(same);
    CHECK(!strcmp(skipped, lost) && !takes);
    /* a draw alone takes it too: into a depth that no one has cleared */
    struct pipe_resource *fresh =
        image(screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_BIND_DEPTH_STENCIL, 2944, 1080);
    struct pipe_context *one = context_made(screen, window, fresh, POSITION_VS, COLOUR_FS);
    struct pipe_context *two = context_made(screen, window, fresh, POSITION_VS, COLOUR_FS);
    view(one, 1024, 768);
    view(two, 1024, 768);
    filled(one);
    CHECK(!skipped[0] && takes);
    filled(two);
    CHECK(!strcmp(skipped, lost) && !takes);
    screen_closed(screen);
}

/* A wide window's whole clear of depth and stencil is due at every stage origin: the first draw at
 * another one clears that stage's planes to the clear's values, over the whole stage and before
 * itself; later draws, there and at the first origin, clear nothing. */
static void wide_clears(void)
{
    struct pipe_screen *screen = screen_made();
    struct pipe_context *p = context_made(
        screen, image(screen, PIPE_FORMAT_B8G8R8A8_UNORM, WINDOW, 2944, 1080),
        image(screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_BIND_DEPTH_STENCIL, 2944, 1080),
        POSITION_VS, COLOUR_FS);
    const struct poulsback_wide *wide = &((struct poulsback_context *)p)->wide;
    const union pipe_color_union black = {.f = {0, 0, 0, 1}};
    view(p, 1024, 768);
    p->clear(p, PIPE_CLEAR_COLOR0 | PIPE_CLEAR_DEPTHSTENCIL, PIPE_MASK_RGBA, 0xff, NULL, &black,
             0.25, 0x5a);
    filled(p);
    CHECK(!skipped[0] && takes == 1 && !wide->view.x);
    view_at(p, 1920, 1024, 768);
    filled(p);
    CHECK(!skipped[0] && takes == 1 && wide->view.x);
    unsigned cleared = 0;
    for (unsigned k = 0; k < object_count; k++) {
        /* the stencil of the clear, always passed and written */
        if ((objects[k].isp[0] & 0xffu) != 0x5au)
            continue;
        cleared++;
        CHECK(!objects[k].before && objects[k].isp_groups);
        /* clip space: a window depth of 0.25 */
        CHECK(objects[k].z[0] == -0.5f && objects[k].z[1] == -0.5f);
        for (unsigned a = 0; a < 2; a++)
            CHECK(objects[k].corner[0][a] == -1.0f && objects[k].corner[1][a] == 1.0f);
    }
    CHECK(cleared == 1);
    const unsigned loads = object_count - cleared;
    filled(p);
    CHECK(!skipped[0] && takes == 1 && object_count == loads);
    view(p, 1024, 768);
    filled(p);
    CHECK(!skipped[0] && takes == 1 && !wide->view.x && object_count == loads);
    screen_closed(screen);
}

/* A rectangle over a whole wide window, larger than the stage, and what decides whether its corners
 * say enough for tiles of it: the w its program gives, and its colours where they are clamped or
 * flat. */
static void wide_rectangles(void)
{
#define RECTANGLE_VS(w, varying)                                                                   \
    "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\nDCL OUT[1], " varying "\n"                  \
    "IMM[0] FLT32 {2.0, 0.0, 0.0, 0.0}\n"                                                          \
    "MOV OUT[0].xyz, IN[0]\nMOV OUT[0].w, " w "\nMOV OUT[1], IN[1]\nEND\n"
#define GENERIC_FS                                                                                 \
    "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\nMOV OUT[0], IN[0]\nEND\n"
    static const char past[] = "a draw past the wide stage";
    enum { INPUT, TWO, ZERO, GENERIC, PROGRAMS };
    static const char *const programs[PROGRAMS] = {
        [INPUT] = RECTANGLE_VS("IN[0]", "COLOR"),
        [TWO] = RECTANGLE_VS("IMM[0].xxxx", "COLOR"),
        [ZERO] = RECTANGLE_VS("IMM[0].yyyy", "COLOR"),
        [GENERIC] = RECTANGLE_VS("IN[0]", "GENERIC[0]"),
    };
    static const struct {
        unsigned program;
        float scale, w, red; /* the corners at +-SCALE, their w, and red at the right ones */
        bool flat, tiled;
    } rows[] = {
        {INPUT, 1, 1, 1, false, true},
        {INPUT, 3, 3, 1, false, true},
        {INPUT, 1, 0, 1, false, false}, /* nothing a w of 0 draws */
        {TWO, 2, 0, 1, false, true},    /* the program's w, whatever the input's */
        {ZERO, 1, 1, 1, false, false},
        {INPUT, 1, 1, 2, false, false},  /* a colour clamps at a tile's own corners */
        {GENERIC, 1, 1, 2, false, true}, /* no other varying does */
        {INPUT, 1, 1, 1, true, false},   /* flat: the red of one of a tile's own corners */
        {INPUT, 1, 1, 0, true, true},    /* one red at every corner */
        {GENERIC, 1, 1, 1, true, true},  /* nor is another varying flat */
    };
    struct pipe_screen *screen = screen_made();
    struct pipe_resource *window = image(screen, PIPE_FORMAT_B8G8R8A8_UNORM, WINDOW, 2944, 1080);
    struct pipe_context *p[PROGRAMS];
    for (unsigned k = 0; k < PROGRAMS; k++)
        p[k] =
            context_made(screen, window, NULL, programs[k], k == GENERIC ? GENERIC_FS : COLOUR_FS);
    for (unsigned k = 0; k < ARRAY_SIZE(rows); k++) {
        const float s = rows[k].scale, w = rows[k].w, red = rows[k].red;
        const float fan[4][8] = {{-s, -s, 0, w, 0, 0, 0, 1},
                                 {s, -s, 0, w, red, 0, 0, 1},
                                 {s, s, 0, w, red, 0, 0, 1},
                                 {-s, s, 0, w, 0, 0, 0, 1}};
        const struct poulsback_wide *wide = &((struct poulsback_context *)p[rows[k].program])->wide;
        drawn(p[rows[k].program], MESA_PRIM_TRIANGLE_FAN, fan, 4, rows[k].flat, PIPE_FACE_NONE,
              PIPE_POLYGON_MODE_FILL, PIPE_POLYGON_MODE_FILL);
        if (!rows[k].tiled) {
            CHECK(!takes && !strcmp(skipped, past));
            continue;
        }
        /* the stage's 2048 columns, then the rest */
        CHECK(!skipped[0] && takes == 2 && wide->tile_count == 2);
        CHECK(!wide->tiles[0].x0 && wide->tiles[0].x1 == 2048 && wide->tiles[1].x0 == 2048 &&
              wide->tiles[1].x1 == 2944);
        CHECK(!wide->rect.x0 && !wide->rect.y0 && wide->rect.x1 == 2944 && wide->rect.y1 == 1080);
    }
    screen_closed(screen);
}

int main(void)
{
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    glsl_type_singleton_init_or_ref();
    chained_draws(); /* first: a process asks once whether the metrics are on */
    face_pair();
    scratch_areas();
    wide_depths();
    wide_clears();
    wide_rectangles();
    printf("poulsback-context-draws: %u checks\n", checks);
    return 0;
}

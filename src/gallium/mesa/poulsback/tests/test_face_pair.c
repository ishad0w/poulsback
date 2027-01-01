// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A triangle draw whose faces have different polygon modes goes to the render as a pair where one
 * two-sided list cannot say it: each face's draw with the other face culled. On a context of the
 * published screen over the capability table's kernel (test_captable_kernel.c): each half of the
 * pair must carry the cull word that an ordinary draw of that face alone has, and the same ISP
 * words, with an offset, with stencil, of either front face, bottom-up, with points and lines of
 * any size, of strips, fans, quads and polygons. The offset of a mode that no face has changes
 * nothing, and a filled face beside a culled one of another mode is drawn as any filled one. A flat
 * polygon with more corners than an outline's list names rows is drawn, too. The loop budget of the
 * call is for both faces: a new bound of a loop that one face would end but the pair cuts has its
 * variant at once. Loops of a pair that no band or slice makes smaller, a fragment program's over
 * two rows and a vertex program's over one polygon, end at the most that one operation may take.
 * Filled faces with a stencil reference or masks each are a pair where the program discards, tests
 * alpha or writes depth, also of each sub-draw, with its loops charged for both faces, and one list
 * where it does not. A face that is drawn alone is one list.
 *
 * usage: poulsback-face-pair */
#include "poulsback_context_private.h"
#include "poulsback_public.h"
#include "test_captable.h"
#include "compiler/glsl_types.h"
#include "tgsi/tgsi_text.h"
#include "sgx535_loop_budget.h"
#include <math.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

/* the context, the loops of its last pair's program, and the cap of its last vertex loops */
static const struct poulsback_context *context;
static struct sgx535_loop_draw pair_loops;
static uint32_t vertex_cap;
uint32_t __real_poulsback_vertex_shader_constants(const struct poulsback_vertex_shader *,
                                                  const void *, uint32_t, uint32_t, uint32_t *,
                                                  uint32_t *);
uint32_t __wrap_poulsback_vertex_shader_constants(const struct poulsback_vertex_shader *,
                                                  const void *, uint32_t, uint32_t, uint32_t *,
                                                  uint32_t *);
uint32_t __wrap_poulsback_vertex_shader_constants(const struct poulsback_vertex_shader *vs,
                                                  const void *cb0, uint32_t bytes, uint32_t cap,
                                                  uint32_t *out, uint32_t *mask_slot)
{
    vertex_cap = cap;
    return __real_poulsback_vertex_shader_constants(vs, cb0, bytes, cap, out, mask_slot);
}

/* the last draws' cull words, and their ISP words */
static unsigned singles, pairs;
static uint32_t single, pair[2];
static uint32_t single_isp[6], pair_isp[2][6];
/* their fragment constants and program words */
struct fragment_words {
    uint32_t constant_count, instruction_count, constant[SGX535_FS_MAX_CONSTANTS];
    uint32_t word[2u * SGX535_FS_MAX_WORDS];
};
static struct fragment_words single_words, pair_words[2];
static void keep_words(struct fragment_words *k, const struct poulsback_frame_fragment *f)
{
    memset(k, 0, sizeof(*k));
    k->constant_count = f->constant_count, k->instruction_count = f->instruction_count;
    CHECK(f->constant_count <= ARRAY_SIZE(k->constant) &&
          2u * f->instruction_count <= ARRAY_SIZE(k->word));
    for (uint32_t i = 0; i < f->constant_count; i++)
        k->constant[i] = f->constants[i];
    for (uint32_t i = 0; i < 2u * f->instruction_count; i++)
        k->word[i] = f->words[i];
}
int __real_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *,
                                        const struct poulsback_frame_shape *,
                                        const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *,
                                        const struct poulsback_frame_shape *,
                                        const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *r,
                                        const struct poulsback_frame_shape *shape,
                                        const struct poulsback_frame_gpu_draw *draw)
{
    singles++;
    single = shape->cull;
    memcpy(single_isp, draw->fragment->isp, sizeof(single_isp));
    keep_words(&single_words, draw->fragment);
    return __real_poulsback_ws_render_draw_gpu(r, shape, draw);
}
int __real_poulsback_ws_render_draw_gpu_pair(struct poulsback_ws_render *,
                                             const struct poulsback_frame_shape *const[2],
                                             const struct poulsback_frame_gpu_draw[2]);
int __wrap_poulsback_ws_render_draw_gpu_pair(struct poulsback_ws_render *,
                                             const struct poulsback_frame_shape *const[2],
                                             const struct poulsback_frame_gpu_draw[2]);
int __wrap_poulsback_ws_render_draw_gpu_pair(struct poulsback_ws_render *r,
                                             const struct poulsback_frame_shape *const shape[2],
                                             const struct poulsback_frame_gpu_draw draw[2])
{
    const struct state *fs = context->bound[FS];
    const struct sgx535_loop_draw *loops =
        poulsback_fragment_loops(fs->u.fs.fold_current ? fs->u.fs.fold_current : fs->u.fs.backend);
    pair_loops = loops ? *loops : (struct sgx535_loop_draw){0};
    pairs++;
    for (unsigned i = 0; i < 2; i++) {
        pair[i] = shape[i]->cull;
        memcpy(pair_isp[i], draw[i].fragment->isp, sizeof(pair_isp[i]));
        keep_words(&pair_words[i], draw[i].fragment);
    }
    return __real_poulsback_ws_render_draw_gpu_pair(r, shape, draw);
}

static void *program(struct pipe_context *p, bool vertex, const char *text)
{
    struct tgsi_token tokens[256];
    CHECK(tgsi_text_translate(text, tokens, ARRAY_SIZE(tokens)));
    const struct pipe_shader_state s = {.type = PIPE_SHADER_IR_TGSI, .tokens = tokens};
    void *made = vertex ? p->create_vs_state(p, &s) : p->create_fs_state(p, &s);
    CHECK(made);
    return made;
}
static unsigned corners = 3;      /* of what is drawn: more are one polygon's */
static unsigned calls = 1;        /* the sub-draws, each of the same corners */
static const float (*polygon)[4]; /* its corners, or NULL: the first of V; flat-shaded */
static void draw_state(struct pipe_context *p, const struct pipe_rasterizer_state *r,
                       enum mesa_prim mode)
{
    static const float v[8][4] = {{-1, -1, 0, 1},    {1, -1, 0, 1},     {0, 1, 0, 1},
                                  {-.1f, 1, 0, 1},   {-.2f, .9f, 0, 1}, {-.3f, .7f, 0, 1},
                                  {-.4f, .5f, 0, 1}, {-.5f, .2f, 0, 1}};
    const struct poulsback_context *c = (const struct poulsback_context *)p;
    context = c;
    singles = pairs = 0;
    p->bind_rasterizer_state(p, p->create_rasterizer_state(p, r));
    p->set_vertex_buffers(
        p, 1,
        &(struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = polygon ? polygon : v});
    const struct pipe_draw_start_count_bias call[2] = {{.count = corners}, {.count = corners}};
    p->draw_vbo(
        p, &(struct pipe_draw_info){.mode = mode, .instance_count = 1, .max_index = corners - 1u},
        0, NULL, call, calls);
    p->flush(p, NULL, 0);
    CHECK(!c->error && !c->skipped && !c->refusal);
}
/* A triangle under CULL with the faces' polygon modes, fill offset on where they differ, and the
 * outline's with OUTLINE. */
static void draw_offset(struct pipe_context *p, unsigned cull, unsigned front, unsigned back,
                        bool outline)
{
    const struct pipe_rasterizer_state r = {.front_ccw = 1,
                                            .cull_face = cull,
                                            .fill_front = front,
                                            .fill_back = back,
                                            .flatshade = !!polygon,
                                            .offset_tri = front != back,
                                            .offset_line = outline,
                                            .offset_units = 1,
                                            .offset_scale = 1,
                                            .half_pixel_center = 1,
                                            .bottom_edge_rule = 1,
                                            .depth_clip_near = 1,
                                            .depth_clip_far = 1,
                                            .line_width = 1,
                                            .point_size = 1};
    draw_state(p, &r, corners > 3 ? MESA_PRIM_POLYGON : MESA_PRIM_TRIANGLES);
}
static void draw(struct pipe_context *p, unsigned cull, unsigned front, unsigned back)
{
    draw_offset(p, cull, front, back, false);
}

/* A draw by a program whose loop has the new bound ROUNDS: whether its variant was compiled. */
static bool bound_drawn(struct pipe_context *p, unsigned front, int rounds)
{
    const struct state *fs = ((const struct poulsback_context *)p)->bound[FS];
    const int constants[4] = {rounds};
    const uint64_t compiled = fs->u.fs.fold_frame;
    p->set_constant_buffer(
        p, MESA_SHADER_FRAGMENT, 0,
        &(struct pipe_constant_buffer){.buffer_size = sizeof(constants), .user_buffer = constants});
    draw(p, PIPE_FACE_NONE, front, PIPE_POLYGON_MODE_FILL);
    return fs->u.fs.fold_frame != compiled;
}
static void loop_of_a_pair(struct pipe_context *p)
{
    enum { FILL = PIPE_POLYGON_MODE_FILL, LINE = PIPE_POLYGON_MODE_LINE };
    p->bind_fs_state(
        p, program(p, false,
                   "FRAG\nDCL OUT[0], COLOR\nDCL CONST[0][0]\nDCL TEMP[0..2]\n"
                   "IMM[0] FLT32 { 0.5, 0.25, 0.125, 1.0 }\nIMM[1] INT32 { 0, 1, 0, 0 }\n"
                   "MOV TEMP[0], IMM[0]\nMOV TEMP[1].x, IMM[1].xxxx\nBGNLOOP\n"
                   "ISGE TEMP[2].x, TEMP[1].xxxx, CONST[0][0].xxxx\nUIF TEMP[2].xxxx\nBRK\nENDIF\n"
                   "MAD TEMP[0], TEMP[0], TEMP[0].yzwx, IMM[0].wzyx\n"
                   "UADD TEMP[1].x, TEMP[1].xxxx, IMM[1].yyyy\nENDLOOP\n"
                   "MOV OUT[0], TEMP[0]\nEND\n"));
    const struct state *fs = ((const struct poulsback_context *)p)->bound[FS];
    CHECK(fs->u.fs.folds == 1);
    CHECK(bound_drawn(p, FILL, 2) && singles == 1); /* the program's first value */
    CHECK(!bound_drawn(p, FILL, 3) && singles == 1);
    const uint32_t k = poulsback_fragment_loop_instructions(fs->u.fs.backend);
    /* the tops that SGX535_LOOP_JOBS jobs hold of one side and of both */
    const uint64_t jobs = (uint64_t)SGX535_LOOP_JOBS * SGX535_LOOP_JOB / (64u * 64u);
    const uint32_t one = (uint32_t)(jobs / sgx535_loop_pixel_price(k, 0)),
                   both = (uint32_t)(jobs / (2u * sgx535_loop_pixel_price(k, 0)));
    CHECK(k && both > 8u && one < 1u << 24);
    const int between = (int)((one + both) / 2u);
    /* in bands: several of either */
    CHECK(!bound_drawn(p, FILL, between) && singles && !pairs);
    CHECK(!bound_drawn(p, LINE, (int)both / 2) && pairs);
    CHECK(bound_drawn(p, LINE, between + 1) && pairs);
    CHECK(bound_drawn(p, FILL, (int)one + 1) && singles);
    /* two rows, which no band makes less: both faces' loops together end at SGX535_LOOP_LEAST */
    struct pipe_viewport_state viewport = context->viewport;
    viewport.scale[1] = -1, viewport.translate[1] = 1;
    p->set_viewport_states(p, 0, 1, &viewport);
    bound_drawn(p, LINE, 8000000);
    CHECK(pairs == 1 && !singles && pair_loops.cut);
    const uint64_t charge = sgx535_loop_charge(&pair_loops, 2u * 2u * 64u);
    CHECK(charge <= SGX535_LOOP_LEAST && charge > SGX535_LOOP_LEAST / 10u * 9u);
    viewport.scale[1] = -32, viewport.translate[1] = 32;
    p->set_viewport_states(p, 0, 1, &viewport);
}
/* A pair draws a polygon whole, however many vertices it has: a loop of an unknown bound in its
 * vertex program gets the rounds that they may take, and the draw is not refused. They are half of
 * SGX535_LOOP_LEAST beside the fragment program's loops, which no slice makes less. */
static void vertex_loop_of_a_polygon(struct pipe_context *p)
{
    const float constants[4] = {1000.0f};
    p->bind_vs_state(
        p, program(p, true,
                   "VERT\nDCL IN[0]\nDCL OUT[0], POSITION\nDCL CONST[0][0]\nDCL TEMP[0..2]\n"
                   "IMM[0] FLT32 { 0.5, 0.25, 0.125, 1.0 }\nIMM[1] FLT32 { 0.0, 1.0, 0.0, 0.0 }\n"
                   "MOV TEMP[0], IN[0]\nMOV TEMP[1].x, IMM[1].yyyy\nBGNLOOP\n"
                   "FSGE TEMP[2].x, TEMP[1].xxxx, CONST[0][0].xxxx\nUIF TEMP[2].xxxx\nBRK\nENDIF\n"
                   "MAD TEMP[0], TEMP[0], TEMP[0].yzwx, IMM[0].wzyx\n"
                   "MAD TEMP[0], TEMP[0], TEMP[0].zwxy, IMM[0].yzwx\n"
                   "MAD TEMP[0], TEMP[0], TEMP[0].wxyz, IMM[0].zwxy\n"
                   "MAD TEMP[0], TEMP[0], TEMP[0].yzwx, IMM[0].xyzw\n"
                   "MAD TEMP[0], TEMP[0], TEMP[0].zwxy, IMM[0].wzyx\n"
                   "ADD TEMP[1].x, TEMP[1].xxxx, TEMP[1].xxxx\nENDLOOP\n"
                   "MOV OUT[0], TEMP[0]\nEND\n"));
    p->set_constant_buffer(
        p, MESA_SHADER_VERTEX, 0,
        &(struct pipe_constant_buffer){.buffer_size = sizeof(constants), .user_buffer = constants});
    corners = 8;
    draw(p, PIPE_FACE_NONE, PIPE_POLYGON_MODE_LINE, PIPE_POLYGON_MODE_FILL);
    CHECK(pairs && !singles); /* in bands, by the last test's fragment program */
    const struct state *vs = ((const struct poulsback_context *)p)->bound[VS];
    const uint32_t k = poulsback_vertex_shader_loop_instructions(vs->u.vs.gpu);
    CHECK(k >= 20u && pair_loops.passes);
    /* its 6 triangles, twice each */
    const uint64_t charge = (vertex_cap + 1ull) * sgx535_loop_vertex_price(k) * 36u;
    CHECK(charge <= SGX535_LOOP_LEAST / 2u && charge > SGX535_LOOP_LEAST / 20u * 9u);
    corners = 3;
}

/* One face's outline names its rows with 16 bits and a pair splits no polygon. */
static void flat_polygon(struct pipe_context *p)
{
    enum { CORNERS = 21850 };
    static float v[CORNERS + 1][4];
    /* the colour of a corner is the next one's place */
    static const struct pipe_vertex_element element[2] = {
        {.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 16},
        {.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 16, .src_offset = 16}};
    for (unsigned k = 0; k <= CORNERS; k++) {
        const float a = 6.2831853f * (float)k / CORNERS;
        memcpy(v[k], (const float[4]){2.0f * cosf(a), 2.0f * sinf(a), 0, 1}, sizeof(v[k]));
    }
    p->bind_vertex_elements_state(p, p->create_vertex_elements_state(p, 2, element));
    p->bind_vs_state(p, program(p, true,
                                "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\n"
                                "DCL OUT[1], COLOR\nMOV OUT[0], IN[0]\nMOV OUT[1], IN[1]\nEND\n"));
    p->bind_fs_state(p, program(p, false,
                                "FRAG\nDCL IN[0], COLOR, COLOR\nDCL OUT[0], COLOR\n"
                                "MOV OUT[0], IN[0]\nEND\n"));
    corners = CORNERS, polygon = v;
    draw_offset(p, PIPE_FACE_NONE, PIPE_POLYGON_MODE_LINE, PIPE_POLYGON_MODE_FILL, true);
    CHECK(pairs == 1 && !singles);
}

/* What needs the pair, one or all together: each half is the draw of its face alone. */
static void states_of_a_pair(struct pipe_context *p, const struct pipe_framebuffer_state *colour)
{
    static const unsigned faces[][2] = {{PIPE_POLYGON_MODE_LINE, PIPE_POLYGON_MODE_FILL},
                                        {PIPE_POLYGON_MODE_FILL, PIPE_POLYGON_MODE_POINT},
                                        {PIPE_POLYGON_MODE_POINT, PIPE_POLYGON_MODE_LINE}};
    static const enum mesa_prim modes[] = {MESA_PRIM_TRIANGLES,    MESA_PRIM_QUADS,
                                           MESA_PRIM_TRIANGLE_FAN, MESA_PRIM_TRIANGLE_STRIP,
                                           MESA_PRIM_QUAD_STRIP,   MESA_PRIM_POLYGON};
    enum { CW = 1, UP = 2, STENCIL = 4, SIZES = 8, ALL = 16 };
    struct pipe_framebuffer_state fb = *colour;
    fb.zsbuf.format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    fb.zsbuf.texture = p->screen->resource_create(
        p->screen, &(struct pipe_resource){.target = PIPE_TEXTURE_2D,
                                           .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                                           .width0 = 64,
                                           .height0 = 64,
                                           .depth0 = 1,
                                           .array_size = 1,
                                           .bind = PIPE_BIND_DEPTH_STENCIL});
    CHECK(fb.zsbuf.texture);
    p->set_framebuffer_state(p, &fb);
    p->set_stencil_ref(p, (struct pipe_stencil_ref){{0x11, 0x22}});
    corners = 4;
    for (unsigned k = 0; k < ALL * ARRAY_SIZE(faces) * ARRAY_SIZE(modes); k++) {
        const unsigned state = k % ALL, *face = faces[k / ALL % ARRAY_SIZE(faces)];
        const enum mesa_prim mode = modes[k / ALL / ARRAY_SIZE(faces)];
        const bool point = face[0] == PIPE_POLYGON_MODE_POINT || face[1] == PIPE_POLYGON_MODE_POINT;
        struct pipe_depth_stencil_alpha_state depth = {0};
        for (unsigned i = 0; i < 2u && state & STENCIL; i++)
            depth.stencil[i] =
                (struct pipe_stencil_state){.enabled = 1,
                                            .func = i ? PIPE_FUNC_NOTEQUAL : PIPE_FUNC_EQUAL,
                                            .zpass_op = PIPE_STENCIL_OP_INCR,
                                            .valuemask = 0xff,
                                            .writemask = 0xff};
        p->bind_depth_stencil_alpha_state(p, p->create_depth_stencil_alpha_state(p, &depth));
        p->set_viewport_states(
            p, 0, 1,
            &(struct pipe_viewport_state){.scale = {32, state & UP ? 32 : -32, 0.5f},
                                          .translate = {32, 32, 0.5f},
                                          .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
                                          .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z,
                                          .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W});
        struct pipe_rasterizer_state r = {.front_ccw = !(state & CW),
                                          .fill_front = face[0],
                                          .fill_back = face[1],
                                          .half_pixel_center = 1,
                                          .bottom_edge_rule = 1,
                                          .depth_clip_near = 1,
                                          .depth_clip_far = 1,
                                          .line_width = state & SIZES ? 3 : 1,
                                          .point_size = state & SIZES ? 5 : 1};
        draw_state(p, &r, mode);
        const bool list = mode == MESA_PRIM_TRIANGLES || mode == MESA_PRIM_QUADS;
        const bool two = state & (CW | UP | STENCIL) ? false
                         : point                     ? !(state & SIZES) && list
                                                     : mode != MESA_PRIM_POLYGON;
        CHECK(two ? singles && !pairs : pairs && !singles);
        if (two)
            continue;
        for (unsigned i = 0; i < 2; i++) {
            r.fill_front = r.fill_back = face[i];
            r.cull_face = i ? PIPE_FACE_FRONT : PIPE_FACE_BACK;
            draw_state(p, &r, mode);
            CHECK(singles && !pairs && single == pair[i] &&
                  !memcmp(single_isp, pair_isp[i], sizeof(single_isp)));
        }
    }
    corners = 3;
}

/* Faces with a stencil state each, by programs that decide on their pixel and one that does not:
 * each half of a pair, and the draw of a face alone, is the draw of a state with this face's
 * stencil for both. */
static void stencil_of_a_face(struct pipe_context *p)
{
    enum { NONE, DISCARD, ALPHA, DEPTH, PROGRAMS };
    enum { REFERENCE, VALUE_MASK, WRITE_MASK, SETS };
    enum { CW = 1, UP = 2, SCISSOR = 4, ALL = 8 };
    static const char *const text[PROGRAMS] = {
        [NONE] = "FRAG\nDCL OUT[0], COLOR\nIMM[0] FLT32 { 1.0, 0.0, 0.0, 0.25 }\n"
                 "MOV OUT[0], IMM[0]\nEND\n",
        [DISCARD] = "FRAG\nDCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\nDCL TEMP[0]\n"
                    "IMM[0] FLT32 { 1.0, 0.0, -20.0, 0.25 }\n"
                    "ADD TEMP[0].x, IN[0].xxxx, IMM[0].zzzz\nKILL_IF TEMP[0].xxxx\n"
                    "MOV OUT[0], IMM[0]\nEND\n",
        [DEPTH] = "FRAG\nDCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\nDCL OUT[1], POSITION\n"
                  "IMM[0] FLT32 { 1.0, 0.0, 0.015, 0.25 }\n"
                  "MUL OUT[1].z, IN[0].xxxx, IMM[0].zzzz\nMOV OUT[0], IMM[0]\nEND\n"};
    static const enum mesa_prim modes[] = {
        MESA_PRIM_TRIANGLES,  MESA_PRIM_TRIANGLE_STRIP, MESA_PRIM_TRIANGLE_FAN, MESA_PRIM_QUADS,
        MESA_PRIM_QUAD_STRIP, MESA_PRIM_POLYGON,        MESA_PRIM_LINES,        MESA_PRIM_POINTS};
    static const unsigned culls[] = {PIPE_FACE_NONE, PIPE_FACE_FRONT, PIPE_FACE_BACK};
    void *fs[PROGRAMS];
    for (unsigned k = 0; k < PROGRAMS; k++)
        fs[k] = program(p, false, text[k == ALPHA ? NONE : k]);
    corners = 4;
    p->set_scissor_states(
        p, 0, 1, &(struct pipe_scissor_state){.minx = 8, .miny = 8, .maxx = 40, .maxy = 40});
    for (unsigned k = 0; k < ALL * SETS * PROGRAMS * ARRAY_SIZE(modes) * ARRAY_SIZE(culls); k++) {
        const unsigned state = k % ALL, set = k / ALL % SETS, kind = k / ALL / SETS % PROGRAMS,
                       cull = culls[k / ALL / SETS / PROGRAMS % ARRAY_SIZE(culls)];
        const enum mesa_prim mode = modes[k / ALL / SETS / PROGRAMS / ARRAY_SIZE(culls)];
        const bool area = mode != MESA_PRIM_LINES && mode != MESA_PRIM_POINTS;
        const uint8_t reference[2] = {0x11, set == REFERENCE ? 0x22 : 0x11};
        struct pipe_depth_stencil_alpha_state z = {.depth_enabled = 1,
                                                   .depth_writemask = 1,
                                                   .depth_func = PIPE_FUNC_LEQUAL,
                                                   .alpha_enabled = kind == ALPHA,
                                                   .alpha_func = PIPE_FUNC_GREATER,
                                                   .alpha_ref_value = 0.5f};
        for (unsigned i = 0; i < 2u; i++)
            z.stencil[i] = (struct pipe_stencil_state){
                .enabled = 1,
                .func = i ? PIPE_FUNC_NOTEQUAL : PIPE_FUNC_EQUAL,
                .fail_op = i ? PIPE_STENCIL_OP_KEEP : PIPE_STENCIL_OP_INVERT,
                .zpass_op = i ? PIPE_STENCIL_OP_REPLACE : PIPE_STENCIL_OP_INCR,
                .valuemask = i && set == VALUE_MASK ? 0x0f : 0xff,
                .writemask = i && set == WRITE_MASK ? 0xf0 : 0xff};
        p->set_viewport_states(
            p, 0, 1,
            &(struct pipe_viewport_state){.scale = {32, state & UP ? 32 : -32, 0.5f},
                                          .translate = {32, 32, 0.5f},
                                          .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
                                          .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z,
                                          .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W});
        struct pipe_rasterizer_state r = {.front_ccw = !(state & CW),
                                          .cull_face = cull,
                                          .scissor = !!(state & SCISSOR),
                                          .half_pixel_center = 1,
                                          .bottom_edge_rule = 1,
                                          .depth_clip_near = 1,
                                          .depth_clip_far = 1,
                                          .line_width = 1,
                                          .point_size = 1};
        p->bind_fs_state(p, fs[kind]);
        p->bind_depth_stencil_alpha_state(p, p->create_depth_stencil_alpha_state(p, &z));
        p->set_stencil_ref(p, (struct pipe_stencil_ref){{reference[0], reference[1]}});
        draw_state(p, &r, mode);
        const bool two = kind != NONE && area && cull == PIPE_FACE_NONE;
        CHECK(two ? pairs && !singles : singles && !pairs);
        if (kind == NONE)
            continue;
        CHECK(!two || pairs == (mode == MESA_PRIM_TRIANGLES ? 1u : 2u));
        if (two) {
            /* a pair for each sub-draw, whose lists no run joins; then one list again, and one run,
             * for a program that does not decide on its pixel (the alpha test's still does) */
            const unsigned one = pairs;
            calls = 2;
            draw_state(p, &r, mode);
            CHECK(pairs == 2u * one && !singles);
            p->bind_fs_state(p, fs[NONE]);
            draw_state(p, &r, mode);
            CHECK(kind == ALPHA ? pairs && !singles : singles && !pairs);
            calls = 1;
            p->bind_fs_state(p, fs[kind]);
            draw_state(p, &r, mode);
        }
        const struct fragment_words alone = single_words;
        uint32_t alone_isp[6];
        memcpy(alone_isp, single_isp, sizeof(alone_isp));
        for (unsigned i = 0; i < 2; i++) {
            if (!two && i != (area && cull == PIPE_FACE_FRONT))
                continue;
            struct pipe_depth_stencil_alpha_state own = z;
            own.stencil[0] = z.stencil[i];
            own.stencil[1] = (struct pipe_stencil_state){0};
            p->bind_depth_stencil_alpha_state(p, p->create_depth_stencil_alpha_state(p, &own));
            p->set_stencil_ref(p, (struct pipe_stencil_ref){{reference[i], 0}});
            if (area)
                r.cull_face = i ? PIPE_FACE_FRONT : PIPE_FACE_BACK;
            draw_state(p, &r, mode);
            CHECK(singles && !pairs);
            CHECK(!two || single == pair[i]);
            CHECK(!memcmp(single_isp, two ? pair_isp[i] : alone_isp, sizeof(single_isp)));
            CHECK(!memcmp(&single_words, two ? &pair_words[i] : &alone, sizeof(single_words)));
        }
    }
    corners = 3;
}

/* The loops of a program that decides on its pixel, under a stencil reference for each face, end
 * where both faces' together have what one draw may take, in bands and in two rows, which no band
 * makes less. */
static void loop_of_two_references(struct pipe_context *p)
{
    struct pipe_depth_stencil_alpha_state z = {0};
    for (unsigned i = 0; i < 2u; i++)
        z.stencil[i] = (struct pipe_stencil_state){.enabled = 1,
                                                   .func = PIPE_FUNC_EQUAL,
                                                   .zpass_op = PIPE_STENCIL_OP_INCR,
                                                   .valuemask = 0xff,
                                                   .writemask = 0xff};
    p->bind_depth_stencil_alpha_state(p, p->create_depth_stencil_alpha_state(p, &z));
    p->set_stencil_ref(p, (struct pipe_stencil_ref){{0x11, 0x22}});
    p->bind_vs_state(
        p, program(p, true, "VERT\nDCL IN[0]\nDCL OUT[0], POSITION\nMOV OUT[0], IN[0]\nEND\n"));
    p->bind_fs_state(
        p, program(p, false,
                   "FRAG\nDCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\nDCL CONST[0][0]\n"
                   "DCL TEMP[0..2]\nIMM[0] FLT32 { 0.5, 0.25, 0.125, -20.0 }\n"
                   "IMM[1] INT32 { 0, 1, 0, 0 }\nADD TEMP[2].x, IN[0].xxxx, IMM[0].wwww\n"
                   "KILL_IF TEMP[2].xxxx\nMOV TEMP[0], IMM[0]\nMOV TEMP[1].x, IMM[1].xxxx\n"
                   "BGNLOOP\nISGE TEMP[2].x, TEMP[1].xxxx, CONST[0][0].xxxx\nUIF TEMP[2].xxxx\n"
                   "BRK\nENDIF\nMAD TEMP[0], TEMP[0], TEMP[0].yzwx, IMM[0].wzyx\n"
                   "UADD TEMP[1].x, TEMP[1].xxxx, IMM[1].yyyy\nENDLOOP\n"
                   "MOV OUT[0], TEMP[0]\nEND\n"));
    struct pipe_viewport_state viewport = context->viewport;
    for (unsigned rows = 64; rows; rows = rows > 2u ? 2u : 0) {
        viewport.scale[0] = 32, viewport.translate[0] = 32;
        viewport.scale[1] = -(float)rows / 2.0f, viewport.translate[1] = (float)rows / 2.0f;
        p->set_viewport_states(p, 0, 1, &viewport);
        bound_drawn(p, PIPE_POLYGON_MODE_FILL, 8000000);
        CHECK(pairs && !singles && pair_loops.cut);
        const uint64_t charge = sgx535_loop_charge(&pair_loops, 2u * rows * 64u),
                       most = rows > 2u ? (uint64_t)SGX535_LOOP_JOBS * SGX535_LOOP_JOB
                                        : SGX535_LOOP_LEAST;
        CHECK(charge <= most && charge > most / 10u * 9u);
    }
    /* one face's loops are a part of a job, and both faces' are not: bands */
    viewport.scale[1] = -32, viewport.translate[1] = 32;
    p->set_viewport_states(p, 0, 1, &viewport);
    const uint64_t round = pair_loops.price * 64u * 64u;
    bound_drawn(p, PIPE_POLYGON_MODE_FILL, (int)(SGX535_LOOP_PART / round / 5u));
    CHECK(pairs == 1 && !singles && !pair_loops.cut);
    bound_drawn(p, PIPE_POLYGON_MODE_FILL, (int)(SGX535_LOOP_PART / round / 5u * 4u));
    CHECK(pairs > 1 && !singles && !pair_loops.cut);
}

static struct pipe_rasterizer_state faces(unsigned front, unsigned back, unsigned cull)
{
    return (struct pipe_rasterizer_state){.front_ccw = 1,
                                          .cull_face = cull,
                                          .fill_front = front,
                                          .fill_back = back,
                                          .offset_units = 2,
                                          .offset_scale = 1,
                                          .half_pixel_center = 1,
                                          .bottom_edge_rule = 1,
                                          .depth_clip_near = 1,
                                          .depth_clip_far = 1,
                                          .line_width = 1,
                                          .point_size = 1};
}
/* The offset of the mode that neither face has changes nothing, in one list and in a pair. */
static void offset_of_no_face(struct pipe_context *p)
{
    static const enum mesa_prim modes[] = {MESA_PRIM_TRIANGLES, MESA_PRIM_TRIANGLE_FAN};
    for (unsigned k = 0; k < 2u * 9u; k++) {
        const unsigned front = k / 2u % 3u, back = k / 6u, absent = 3u - front - back;
        if (front == back)
            continue;
        struct pipe_rasterizer_state r = faces(front, back, PIPE_FACE_NONE);
        draw_state(p, &r, modes[k % 2u]);
        const unsigned one = singles, two = pairs;
        uint32_t want[2][6];
        memcpy(want, one ? &single_isp : pair_isp, one ? sizeof(want[0]) : sizeof(want));
        r.offset_tri = absent == PIPE_POLYGON_MODE_FILL;
        r.offset_line = absent == PIPE_POLYGON_MODE_LINE;
        r.offset_point = absent == PIPE_POLYGON_MODE_POINT;
        draw_state(p, &r, modes[k % 2u]);
        CHECK(one + two && singles == one && pairs == two);
        CHECK(!memcmp(want, one ? &single_isp : pair_isp, one ? sizeof(want[0]) : sizeof(want)));
    }
}
/* A constant false edge flag culls the faces that are not FILL (Mesa's _PolygonModeAlwaysCulls):
 * the other face is drawn as where both are filled. */
static void filled_face_stays(struct pipe_context *p)
{
    for (unsigned k = 0; k < 4; k++) {
        const unsigned mode = k & 2u ? PIPE_POLYGON_MODE_POINT : PIPE_POLYGON_MODE_LINE,
                       cull = k & 1u ? PIPE_FACE_FRONT : PIPE_FACE_BACK;
        struct pipe_rasterizer_state r = faces(k & 1u ? mode : PIPE_POLYGON_MODE_FILL,
                                               k & 1u ? PIPE_POLYGON_MODE_FILL : mode, cull);
        r.offset_tri = 1;
        draw_state(p, &r, MESA_PRIM_TRIANGLES);
        CHECK(singles == 1 && !pairs);
        const uint32_t word = single;
        uint32_t want[6];
        memcpy(want, single_isp, sizeof(want));
        r.fill_front = r.fill_back = PIPE_POLYGON_MODE_FILL;
        draw_state(p, &r, MESA_PRIM_TRIANGLES);
        CHECK(singles == 1 && single == word && !memcmp(want, single_isp, sizeof(want)));
    }
}

int main(void)
{
    enum { FILL = PIPE_POLYGON_MODE_FILL, LINE = PIPE_POLYGON_MODE_LINE };
    static const struct pipe_blend_state blend = {.rt[0].colormask = PIPE_MASK_RGBA};
    static const struct pipe_depth_stencil_alpha_state depth;
    static const struct pipe_vertex_element element = {.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                                       .src_stride = 16};
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    glsl_type_singleton_init_or_ref();
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    struct pipe_context *p = screen ? screen->context_create(screen, NULL, 0) : NULL;
    CHECK(p);
    struct pipe_framebuffer_state fb = {.width = 64, .height = 64, .nr_cbufs = 1};
    fb.cbufs[0].format = PIPE_FORMAT_B8G8R8A8_UNORM;
    fb.cbufs[0].texture = screen->resource_create(
        screen, &(struct pipe_resource){.target = PIPE_TEXTURE_2D,
                                        .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                        .width0 = 64,
                                        .height0 = 64,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW});
    CHECK(fb.cbufs[0].texture);
    p->bind_blend_state(p, p->create_blend_state(p, &blend));
    p->bind_depth_stencil_alpha_state(p, p->create_depth_stencil_alpha_state(p, &depth));
    p->bind_vertex_elements_state(p, p->create_vertex_elements_state(p, 1, &element));
    p->bind_vs_state(
        p, program(p, true, "VERT\nDCL IN[0]\nDCL OUT[0], POSITION\nMOV OUT[0], IN[0]\nEND\n"));
    p->bind_fs_state(p, program(p, false,
                                "FRAG\nDCL OUT[0], COLOR\nIMM[0] FLT32 { 1.0, 0.0, 0.0, 1.0 }\n"
                                "MOV OUT[0], IMM[0]\nEND\n"));
    p->set_framebuffer_state(p, &fb);
    p->set_viewport_states(
        p, 0, 1,
        &(struct pipe_viewport_state){.scale = {32, -32, 0.5f},
                                      .translate = {32, 32, 0.5f},
                                      .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
                                      .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z,
                                      .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W});
    p->set_sample_mask(p, UINT_MAX);
    draw(p, PIPE_FACE_BACK, FILL, FILL);
    CHECK(singles == 1 && !pairs);
    const uint32_t front = single;
    draw(p, PIPE_FACE_FRONT, FILL, FILL);
    CHECK(singles == 1 && !pairs);
    const uint32_t back = single;
    CHECK(front == POULSBACK_FRAME_CULL_CW && back == POULSBACK_FRAME_CULL_CCW);
    draw(p, PIPE_FACE_NONE, LINE, FILL);
    CHECK(pairs == 1 && pair[0] == front && pair[1] == back);
    draw(p, PIPE_FACE_NONE, FILL, LINE);
    CHECK(pairs == 1 && pair[0] == front && pair[1] == back);
    draw_offset(p, PIPE_FACE_NONE, LINE, FILL, true);
    CHECK(pairs == 1 && !singles && pair[0] == front && pair[1] == back);
    draw_offset(p, PIPE_FACE_NONE, FILL, LINE, true);
    CHECK(pairs == 1 && !singles && pair[0] == front && pair[1] == back);
    offset_of_no_face(p);
    filled_face_stays(p);
    loop_of_a_pair(p);
    vertex_loop_of_a_polygon(p);
    states_of_a_pair(p, &fb);
    stencil_of_a_face(p);
    loop_of_two_references(p);
    flat_polygon(p);
    puts("face pair: each half culls the other face, as a draw of its face alone does");
    return 0;
}

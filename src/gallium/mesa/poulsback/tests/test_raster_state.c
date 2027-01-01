// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The rasterizer state a draw may have: every state without a path is refused
 * under its own name, so a draw never goes out as if the state were absent. The
 * bound-state check is per state. The stipple flags refuse no state and no line, as st sets them
 * from the GL state whatever is drawn; only a polygon with a LINE face is refused under line
 * stipple. Smooth lines, points and polygons are drawn aliased. Polygon mode LINE and POINT is
 * per triangle draw: any two faces of any primitive go ahead with the LINETRI or POINTTRI object of
 * each, in one two-sided list or as a pair (polygon_pair), but for the states refused by name.
 * Points and lines, one pixel or wide, draw into a depth-only framebuffer as triangles do; an
 * adjacency primitive meets a colour target's refusal. The context's own checks run on a bare
 * depth-only context; no GPU, GL or device.
 *
 * usage: poulsback-raster-state */
#include "poulsback_context.c"
#include "nir_builder.h"

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

/* One row per state refusal: the name a skipped draw prints and the state that
 * earns it. */
#define ROWS(X)                                                                                    \
    X(polygon_offset, "polygon offset", r->offset_tri = 1; r->offset_clamp = 1)                    \
    X(multisample, "an unsupported rasterizer state", r->multisample = 1)

#define X(id, why, set)                                                                            \
    static void set_##id(struct pipe_rasterizer_state *r)                                          \
    {                                                                                              \
        set;                                                                                       \
    }
ROWS(X)
#undef X

/* Line and point effects by primitive: the flags set, the primitive drawn and
 * the refusal, or NULL when the draw goes ahead. */
enum { F_STIPPLE = 1, F_LINE = 2, F_POINT = 4, F_ALL = F_STIPPLE | F_LINE | F_POINT };
static const struct {
    enum mesa_prim mode;
    unsigned flags;
    const char *refusal;
} prims[] = {
    {MESA_PRIM_LINES, F_LINE, NULL},
    {MESA_PRIM_LINE_LOOP, F_LINE, NULL},
    {MESA_PRIM_LINE_STRIP, F_LINE, NULL},
    {MESA_PRIM_LINES_ADJACENCY, F_LINE, NULL},
    {MESA_PRIM_LINE_STRIP_ADJACENCY, F_LINE, NULL},
    {MESA_PRIM_LINES, F_STIPPLE, NULL},
    {MESA_PRIM_LINE_LOOP, F_STIPPLE, NULL},
    {MESA_PRIM_LINE_STRIP, F_STIPPLE, NULL},
    {MESA_PRIM_LINES_ADJACENCY, F_STIPPLE, NULL},
    {MESA_PRIM_LINE_STRIP_ADJACENCY, F_STIPPLE, NULL},
    {MESA_PRIM_LINES, F_STIPPLE | F_LINE, NULL},
    {MESA_PRIM_LINES, F_POINT, NULL},
    {MESA_PRIM_LINE_STRIP, F_POINT, NULL},
    {MESA_PRIM_POINTS, F_POINT, NULL},
    {MESA_PRIM_POINTS, F_STIPPLE | F_LINE, NULL},
    {MESA_PRIM_POINTS, 0, NULL},
    {MESA_PRIM_LINES, 0, NULL},
    {MESA_PRIM_TRIANGLES, F_ALL, NULL},
    {MESA_PRIM_TRIANGLE_STRIP, F_ALL, NULL},
    {MESA_PRIM_TRIANGLE_FAN, F_ALL, NULL},
    {MESA_PRIM_QUADS, F_ALL, NULL},
    {MESA_PRIM_QUAD_STRIP, F_ALL, NULL},
    {MESA_PRIM_POLYGON, F_ALL, NULL},
};

/* Polygon mode by face pair, primitive and the line, point and clip state beside it: the
 * refusal, or NULL when the draw goes ahead. */
enum {
    P_SMOOTH = 1,
    P_STIPPLE = 2,
    P_SIZE = 4,
    P_SPRITE = 8,
    P_CLIP = 16,
    P_OFFSET = 32,
    P_POLY_STIPPLE = 64,
    P_CULL = 128
};
#define FILL PIPE_POLYGON_MODE_FILL
#define LINE PIPE_POLYGON_MODE_LINE
#define POINT PIPE_POLYGON_MODE_POINT
static const char pair_refusal[] = "a polygon mode other than FILL, LINE and POINT",
                  stipple_refusal[] = "mixed polygon modes with polygon stipple",
                  cull_refusal[] = "mixed polygon modes with face culling",
                  point_refusal[] =
                      "polygon mode POINT with a program point size or a sprite coordinate",
                  line_refusal[] = "polygon mode LINE with stippled lines",
                  clip_refusal[] = "polygon mode LINE or POINT with user clip planes";
static const struct {
    unsigned front, back;
    enum mesa_prim mode;
    unsigned flags;
    const char *refusal;
} modes[] = {
    {LINE, LINE, MESA_PRIM_TRIANGLES, P_OFFSET, NULL},
    {POINT, POINT, MESA_PRIM_TRIANGLES, P_OFFSET, NULL},
    {LINE, FILL, MESA_PRIM_TRIANGLES, P_OFFSET, NULL},
    /* the pattern is a filled face's */
    {LINE, LINE, MESA_PRIM_TRIANGLES, P_POLY_STIPPLE, NULL},
    {POINT, POINT, MESA_PRIM_TRIANGLES, P_POLY_STIPPLE, NULL},
    {LINE, POINT, MESA_PRIM_TRIANGLES, P_POLY_STIPPLE, NULL},
    {LINE, FILL, MESA_PRIM_TRIANGLES, P_POLY_STIPPLE, stipple_refusal},
    {FILL, POINT, MESA_PRIM_QUADS, P_POLY_STIPPLE, stipple_refusal},
    {LINE, LINE, MESA_PRIM_TRIANGLES, P_CULL, NULL},
    {POINT, POINT, MESA_PRIM_TRIANGLES, P_CULL, NULL},
    {LINE, LINE, MESA_PRIM_TRIANGLES, 0, NULL},
    {LINE, LINE, MESA_PRIM_TRIANGLE_STRIP, 0, NULL},
    {LINE, LINE, MESA_PRIM_TRIANGLE_FAN, 0, NULL},
    {POINT, POINT, MESA_PRIM_TRIANGLES, 0, NULL},
    {LINE, FILL, MESA_PRIM_TRIANGLES, 0, NULL},
    {FILL, FILL, MESA_PRIM_QUADS, P_SMOOTH | P_STIPPLE | P_SIZE | P_SPRITE | P_CLIP, NULL},
    {PIPE_POLYGON_MODE_FILL_RECTANGLE, PIPE_POLYGON_MODE_FILL_RECTANGLE, MESA_PRIM_TRIANGLES, 0,
     pair_refusal},
    {PIPE_POLYGON_MODE_FILL_RECTANGLE, LINE, MESA_PRIM_TRIANGLES, 0, pair_refusal},
    {LINE, PIPE_POLYGON_MODE_FILL_RECTANGLE, MESA_PRIM_TRIANGLES, 0, pair_refusal},
    {FILL, LINE, MESA_PRIM_TRIANGLES, 0, NULL},
    {FILL, LINE, MESA_PRIM_QUADS, 0, NULL},
    {FILL, LINE, MESA_PRIM_TRIANGLES, P_SMOOTH, NULL},
    {FILL, LINE, MESA_PRIM_QUADS, P_SMOOTH, NULL},
    {FILL, LINE, MESA_PRIM_QUADS, P_SMOOTH | P_STIPPLE, line_refusal},
    {FILL, LINE, MESA_PRIM_TRIANGLES, P_STIPPLE, line_refusal},
    {FILL, LINE, MESA_PRIM_TRIANGLES, P_CLIP, clip_refusal},
    {POINT, FILL, MESA_PRIM_TRIANGLES, 0, NULL},
    {POINT, FILL, MESA_PRIM_TRIANGLE_FAN, P_OFFSET, NULL},
    {POINT, FILL, MESA_PRIM_POLYGON, 0, NULL},
    {FILL, POINT, MESA_PRIM_TRIANGLES, 0, NULL},
    {FILL, POINT, MESA_PRIM_TRIANGLE_FAN, P_OFFSET, NULL},
    {FILL, POINT, MESA_PRIM_POLYGON, 0, NULL},
    {LINE, POINT, MESA_PRIM_TRIANGLES, 0, NULL},
    {LINE, POINT, MESA_PRIM_TRIANGLE_FAN, P_OFFSET, NULL},
    {LINE, POINT, MESA_PRIM_POLYGON, 0, NULL},
    {POINT, LINE, MESA_PRIM_TRIANGLES, 0, NULL},
    {POINT, LINE, MESA_PRIM_TRIANGLE_FAN, P_OFFSET, NULL},
    {POINT, LINE, MESA_PRIM_POLYGON, 0, NULL},
    {LINE, LINE, MESA_PRIM_QUADS, 0, NULL},
    {POINT, POINT, MESA_PRIM_QUADS, 0, NULL},
    {LINE, FILL, MESA_PRIM_QUADS, 0, NULL},
    {LINE, LINE, MESA_PRIM_QUADS, P_SMOOTH, NULL},
    {POINT, POINT, MESA_PRIM_QUADS, P_CLIP, clip_refusal},
    {LINE, LINE, MESA_PRIM_POLYGON, 0, NULL},
    {LINE, LINE, MESA_PRIM_POLYGON, P_CULL, NULL},
    {LINE, LINE, MESA_PRIM_TRIANGLE_STRIP, P_CULL, NULL},
    {POINT, POINT, MESA_PRIM_TRIANGLE_FAN, P_CULL, NULL},
    {LINE, LINE, MESA_PRIM_QUAD_STRIP, P_CULL, NULL},
    {POINT, POINT, MESA_PRIM_POLYGON, P_CULL, NULL},
    {LINE, LINE, MESA_PRIM_QUAD_STRIP, 0, NULL},
    {POINT, POINT, MESA_PRIM_QUAD_STRIP, 0, NULL},
    {LINE, FILL, MESA_PRIM_QUAD_STRIP, 0, NULL},
    {POINT, POINT, MESA_PRIM_POLYGON, 0, NULL},
    {LINE, FILL, MESA_PRIM_POLYGON, 0, NULL},
    {POINT, POINT, MESA_PRIM_TRIANGLES, P_SIZE, point_refusal},
    {POINT, POINT, MESA_PRIM_TRIANGLES, P_SPRITE, point_refusal},
    {POINT, POINT, MESA_PRIM_TRIANGLES, P_SMOOTH | P_STIPPLE, NULL},
    {LINE, LINE, MESA_PRIM_TRIANGLES, P_SMOOTH, NULL},
    {LINE, FILL, MESA_PRIM_TRIANGLE_FAN, P_STIPPLE, line_refusal},
    {LINE, LINE, MESA_PRIM_TRIANGLES, P_SIZE | P_SPRITE, NULL},
    {LINE, LINE, MESA_PRIM_TRIANGLES, P_CLIP, clip_refusal},
    {POINT, POINT, MESA_PRIM_TRIANGLE_STRIP, P_CLIP, clip_refusal},
    /* points and lines are not polygons: any mode, flags their own */
    {POINT, LINE, MESA_PRIM_POINTS, P_CLIP, NULL},
    {FILL, POINT, MESA_PRIM_LINES, P_CLIP | P_SIZE, NULL},
};

/* A vertex program as st makes it while edge flags vary (nir_lower_passthrough_edgeflags): the
 * position and the edge flag, its last input, passed through. */
static struct poulsback_vertex_shader *edge_flag_program(unsigned edge)
{
    static const nir_shader_compiler_options options = {0};
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX, &options, "edge-flags");
    nir_variable *in = nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "pos");
    nir_variable *out = nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "out");
    in->data.location = VERT_ATTRIB_GENERIC0;
    out->data.location = VARYING_SLOT_POS;
    nir_store_var(&b, out, nir_load_var(&b, in), 0xf);
    if (edge) {
        nir_variable *flag =
            nir_variable_create(b.shader, nir_var_shader_in, glsl_vec4_type(), "edgeflag");
        nir_variable *edge_out =
            nir_variable_create(b.shader, nir_var_shader_out, glsl_vec4_type(), "edge");
        flag->data.location = VERT_ATTRIB_EDGEFLAG;
        flag->data.driver_location = 1;
        edge_out->data.location = VARYING_SLOT_EDGE;
        nir_def *value = nir_load_var(&b, flag);
        nir_store_var(&b, edge_out, edge == 2 ? nir_fneg(&b, value) : value, 0xf);
    }
    nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));
    const char *refusal = NULL;
    struct poulsback_vertex_shader *vs =
        poulsback_vertex_shader_create(SGX_USE_SGX535, b.shader, &refusal);
    if (!vs)
        fprintf(stderr, "edge flag program refused: %s\n", refusal ? refusal : "?");
    ralloc_free(b.shader);
    return vs;
}

/* The objects and widths gpu_fragment_bind gives a triangle draw's faces: FRONT and BACK as
 * ISPA 18:15 and 31:28 values, BACK_OWN when they differ. */
static void check_objects(struct pipe_rasterizer_state *r, unsigned front, unsigned back,
                          uint8_t object, uint8_t width, uint8_t back_object, uint8_t back_width)
{
    struct sgx535_isp_state isp;
    memset(&isp, 0xa5, sizeof(isp));
    r->fill_front = front, r->fill_back = back;
    polygon_mode_isp(r, &isp);
    CHECK(isp.object == object && isp.width == width && isp.back_own == (front != back) &&
          isp.back_object == back_object && isp.back_width == back_width);
}

/* What draw() asks of the two checks, in its order. */
static bool draw_supported(struct poulsback_context *c, enum mesa_prim mode)
{
    return bound_state_supported(c) && primitive_state_supported(c, mode);
}

int main(void)
{
    static const struct {
        const char *refusal;
        void (*set)(struct pipe_rasterizer_state *);
    } rows[] = {
#define X(id, why, set) {why, set_##id},
        ROWS(X)
#undef X
    };
    static struct state states[STATE_KINDS];
    static struct pipe_resource depth;
    struct poulsback_context *c = calloc(1, sizeof(*c));
    CHECK(c);
    c->sample_mask = ~0u;
    c->have_viewport = true;
    c->fb.width = c->fb.height = 64;
    c->fb.zsbuf.texture = &depth;
    c->viewport.scale[0] = c->viewport.translate[0] = c->viewport.translate[1] = 32;
    c->viewport.scale[1] = -32;
    for (unsigned k = 0; k < STATE_KINDS; k++)
        c->bound[k] = &states[k];
    struct pipe_rasterizer_state *r = &states[RASTER].u.raster;
    const struct pipe_rasterizer_state plain = {
        .depth_clip_near = 1, .depth_clip_far = 1, .front_ccw = 1};

    *r = plain;
    CHECK(bound_state_supported(c));
    for (unsigned i = 0; i < ARRAY_SIZE(rows); i++) {
        *r = plain;
        rows[i].set(r);
        c->refusal = NULL;
        CHECK(!bound_state_supported(c));
        CHECK(c->refusal && !strcmp(c->refusal, rows[i].refusal));
    }
    /* Offset enables follow each face, and native line/point draws are unchanged. */
    for (unsigned kind = 0; kind < 2; kind++) {
        const unsigned face_mode = kind ? POINT : LINE;
        *r = plain;
        r->offset_line = !kind;
        r->offset_point = kind;
        r->point_size = r->line_width = 1.0f;
        c->refusal = NULL;
        CHECK(draw_supported(c, MESA_PRIM_QUADS) && !c->refusal);
        r->fill_front = r->fill_back = face_mode;
        c->refusal = NULL;
        CHECK(draw_supported(c, MESA_PRIM_TRIANGLES) && !c->refusal);
        r->fill_back = FILL;
        c->refusal = NULL;
        CHECK(draw_supported(c, MESA_PRIM_LINES) && !c->refusal);
        CHECK(draw_supported(c, MESA_PRIM_TRIANGLES) && !c->refusal);
        CHECK(polygon_pair(c, MESA_PRIM_TRIANGLES));
        struct sgx535_isp_state front = {0}, back = {0};
        polygon_pair_isp(r, PIPE_FACE_FRONT, &front);
        polygon_pair_isp(r, PIPE_FACE_BACK, &back);
        CHECK(front.offset && !back.offset && !front.back_own && !back.back_own);
        CHECK(front.object == (kind ? SGX535_ISP_POINTTRI : SGX535_ISP_LINETRI));
        CHECK(back.object == SGX535_ISP_TRIANGLES);
        r->fill_front = FILL;
        r->fill_back = face_mode;
        c->refusal = NULL;
        CHECK(draw_supported(c, MESA_PRIM_TRIANGLES) && !c->refusal);
        polygon_pair_isp(r, PIPE_FACE_FRONT, &front);
        polygon_pair_isp(r, PIPE_FACE_BACK, &back);
        CHECK(!front.offset && back.offset);
        /* the offset on for both faces: the same pair, each with it, of polygons too */
        r->offset_tri = 1;
        for (unsigned filled = 0; filled < 2; filled++) {
            r->fill_front = filled ? FILL : face_mode, r->fill_back = filled ? face_mode : FILL;
            c->refusal = NULL;
            CHECK(polygon_pair(c, MESA_PRIM_POLYGON) && draw_supported(c, MESA_PRIM_TRIANGLES) &&
                  draw_supported(c, MESA_PRIM_POLYGON) && !c->refusal);
            polygon_pair_isp(r, PIPE_FACE_FRONT, &front);
            polygon_pair_isp(r, PIPE_FACE_BACK, &back);
            CHECK(front.offset && back.offset && !front.back_own && !back.back_own);
            const uint8_t outline = kind ? SGX535_ISP_POINTTRI : SGX535_ISP_LINETRI;
            CHECK(front.object == (filled ? SGX535_ISP_TRIANGLES : outline) &&
                  back.object == (filled ? outline : SGX535_ISP_TRIANGLES));
        }
        r->offset_clamp = 1;
        c->refusal = NULL;
        CHECK(!draw_supported(c, MESA_PRIM_TRIANGLES));
        r->offset_clamp = 0;
        r->offset_tri = 0;
        r->cull_face = PIPE_FACE_BACK;
        c->refusal = NULL;
        CHECK(!polygon_pair(c, MESA_PRIM_TRIANGLES));
        CHECK(draw_supported(c, MESA_PRIM_TRIANGLES) && !c->refusal);
    }
    /* Replayed strip/fan vertices count in the draw cap and in every pair's job. */
    CHECK(polygon_pair_vertices(MESA_PRIM_TRIANGLES, 9) == 18);
    CHECK(polygon_pair_vertices(MESA_PRIM_TRIANGLE_STRIP, 5) == 18);
    CHECK(polygon_pair_vertices(MESA_PRIM_TRIANGLE_FAN, 5) == 18);
    CHECK(polygon_pair_vertices(MESA_PRIM_QUADS, 8) == 24);
    CHECK(polygon_pair_vertices(MESA_PRIM_POLYGON, 6) == 24);
    CHECK(polygon_pair_vertices(MESA_PRIM_TRIANGLE_STRIP, 2) == 0);
    /* a vertex loop cap's instances: the call's invocations as the hardware's lists */
    CHECK(list_vertices(MESA_PRIM_TRIANGLE_STRIP, 5) == 9 &&
          list_vertices(MESA_PRIM_TRIANGLE_FAN, 5) == 9);
    CHECK(list_vertices(MESA_PRIM_POLYGON, 6) == 12 && list_vertices(MESA_PRIM_QUADS, 8) == 12);
    CHECK(list_vertices(MESA_PRIM_QUAD_STRIP, 6) == 12 &&
          list_vertices(MESA_PRIM_LINE_STRIP, 3) == 4);
    CHECK(list_vertices(MESA_PRIM_LINE_LOOP, 3) == 6 && list_vertices(MESA_PRIM_POINTS, 7) == 7);
    CHECK(list_vertices(MESA_PRIM_TRIANGLES, 7) == 6 &&
          !list_vertices(MESA_PRIM_TRIANGLE_STRIP, 2));
    /* The emitted state uses the enable for its primitive and polygon mode. */
    for (unsigned kind = 0; kind < 2; kind++) {
        *r = plain;
        r->fill_front = r->fill_back = kind ? POINT : LINE;
        r->offset_line = !kind;
        r->offset_point = kind;
        r->offset_units = -1.0f;
        struct sgx535_isp_state isp = {.offset = 0, .offset_units = 0};
        polygon_mode_isp(r, &isp);
        CHECK(isp.object == (kind ? SGX535_ISP_POINTTRI : SGX535_ISP_LINETRI));
        polygon_offset_isp(r, MESA_PRIM_TRIANGLES, &isp);
        CHECK(isp.offset && isp.offset_units == -1.0f);
        struct sgx535_isp_words words;
        CHECK(sgx535_isp_words(SGX_USE_SGX535, &isp, &words));
        CHECK(((words.ispa >> 15) & 15u) == isp.object);
        CHECK((words.ispb & (31u << 15)) == (31u << 15));
        r->offset_clamp = 1.0f;
        c->refusal = NULL;
        CHECK(!draw_supported(c, MESA_PRIM_TRIANGLES));
        r->offset_clamp = 0;
        r->offset_units = NAN;
        c->refusal = NULL;
        CHECK(!draw_supported(c, MESA_PRIM_TRIANGLES));
        /* the offset of filled faces, where no face is filled */
        r->offset_tri = 1, r->offset_line = r->offset_point = 0;
        c->refusal = NULL;
        CHECK(bound_state_supported(c) && draw_supported(c, MESA_PRIM_TRIANGLES) && !c->refusal);
        r->fill_back = FILL;
        CHECK(!bound_state_supported(c));
        r->fill_back = r->fill_front;
        r->offset_tri = 0, r->offset_line = !kind, r->offset_point = kind;
        r->offset_units = -1.0f;
        polygon_offset_isp(r, MESA_PRIM_LINES, &isp);
        CHECK(!isp.offset);
        isp.offset = 1;
        polygon_offset_isp(r, MESA_PRIM_POINTS, &isp);
        CHECK(!isp.offset);
        r->offset_line = r->offset_point = 0;
        isp.offset = 1;
        polygon_offset_isp(r, MESA_PRIM_TRIANGLES, &isp);
        CHECK(!isp.offset);
    }
    /* user clip planes are no refusal: st puts them in the vertex program, as caps.clip_planes
     * is 0 */
    *r = plain;
    r->clip_plane_enable = 0xff;
    c->refusal = NULL;
    CHECK(bound_state_supported(c) && !c->refusal);
    /* smooth polygons are drawn aliased: no refusal either */
    *r = plain;
    r->poly_smooth = 1;
    c->refusal = NULL;
    CHECK(bound_state_supported(c) && !c->refusal);
    /* polygon stipple is no refusal of the state: the draw serves it (a program variant) or
     * refuses it by name in its own path (test_polygon_stipple.c), on any primitive */
    *r = plain;
    r->poly_stipple_enable = 1;
    c->refusal = NULL;
    CHECK(bound_state_supported(c) && !c->refusal);
    for (unsigned i = 0; i < ARRAY_SIZE(prims); i++)
        CHECK(draw_supported(c, prims[i].mode) && !c->refusal);
    for (unsigned i = 0; i < ARRAY_SIZE(prims); i++) {
        *r = plain;
        r->line_stipple_enable = !!(prims[i].flags & F_STIPPLE);
        r->line_smooth = !!(prims[i].flags & F_LINE);
        r->point_smooth = !!(prims[i].flags & F_POINT);
        c->refusal = NULL;
        /* never a state refusal: a left-on flag must not stop the other primitives */
        CHECK(bound_state_supported(c) && !c->refusal);
        CHECK(draw_supported(c, prims[i].mode) == !prims[i].refusal);
        CHECK(prims[i].refusal ? c->refusal && !strcmp(c->refusal, prims[i].refusal) : !c->refusal);
    }
    /* polygon mode: never a state refusal; the draw takes or refuses it */
    for (unsigned i = 0; i < ARRAY_SIZE(modes); i++) {
        *r = plain;
        r->fill_front = modes[i].front, r->fill_back = modes[i].back;
        r->line_smooth = !!(modes[i].flags & P_SMOOTH);
        r->line_stipple_enable = !!(modes[i].flags & P_STIPPLE);
        r->point_size_per_vertex = !!(modes[i].flags & P_SIZE);
        r->point_quad_rasterization = r->sprite_coord_enable = !!(modes[i].flags & P_SPRITE);
        r->clip_plane_enable = modes[i].flags & P_CLIP ? 1u : 0u;
        r->offset_tri = !!(modes[i].flags & P_OFFSET);
        r->poly_stipple_enable = !!(modes[i].flags & P_POLY_STIPPLE);
        r->cull_face = modes[i].flags & P_CULL ? PIPE_FACE_BACK : PIPE_FACE_NONE;
        c->refusal = NULL;
        CHECK(bound_state_supported(c) && !c->refusal);
        CHECK(draw_supported(c, modes[i].mode) == !modes[i].refusal);
        CHECK(modes[i].refusal ? c->refusal && !strcmp(c->refusal, modes[i].refusal) : !c->refusal);
    }
    /* Mesa folds a constant false edge flag into both-face culling; the GPU path
     * already treats this as a successful no-op for triangles and polygons. */
    *r = plain;
    r->fill_front = r->fill_back = LINE;
    r->cull_face = PIPE_FACE_FRONT_AND_BACK;
    c->refusal = NULL;
    CHECK(draw_supported(c, MESA_PRIM_TRIANGLES) && !c->refusal);
    c->refusal = NULL;
    CHECK(draw_supported(c, MESA_PRIM_POLYGON) && !c->refusal);
    c->refusal = NULL;
    CHECK(draw_supported(c, MESA_PRIM_QUADS) && !c->refusal);
    {
        struct poulsback_vertex_shader *vs = edge_flag_program(0);
        struct pipe_draw_info info = {.mode = MESA_PRIM_POLYGON};
        const struct pipe_draw_start_count_bias draw = {.count = 4};
        CHECK(vs);
        states[VS].u.vs.gpu = vs;
        states[FS].u.fs.backend = (struct poulsback_fragment *)c; /* never used by a culled draw */
        CHECK(!c->frame && gpu_draw(c, &info, NULL, &draw, 1, false) == 1 && !c->frame &&
              !c->refusal);
        states[VS].u.vs.gpu = NULL;
        states[FS].u.fs.backend = NULL;
        poulsback_vertex_shader_destroy(vs);
    }
    c->refusal = NULL;
    CHECK(draw_supported(c, MESA_PRIM_POINTS) && !c->refusal);

    /* Equal modes with a single cull take the EDGETRIS path of every triangle form with the
     * filled draw's words: a CW front face sends the cull word of the CCW front's other face
     * (MTE CULLMODE 1 or 2, the CCW window's pair), a bottom-up FBO the same words (st's
     * inverted front_ccw alone selects them), stencil its ISPC next to the unchanged cull word. */
    c->fb.zsbuf.format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    static const enum mesa_prim cull_modes[] = {MESA_PRIM_TRIANGLES,      MESA_PRIM_QUADS,
                                                MESA_PRIM_TRIANGLE_STRIP, MESA_PRIM_TRIANGLE_FAN,
                                                MESA_PRIM_POLYGON,        MESA_PRIM_QUAD_STRIP};
    for (unsigned point = 0; point < 2; ++point)
        for (unsigned side = 0; side < 2; ++side)
            for (unsigned m = 0; m < ARRAY_SIZE(cull_modes); ++m)
                for (unsigned cw = 0; cw < 2; ++cw) {
                    *r = plain;
                    r->fill_front = r->fill_back = point ? POINT : LINE;
                    r->cull_face = side ? PIPE_FACE_BACK : PIPE_FACE_FRONT;
                    r->front_ccw = !cw;
                    r->line_width = 1;
                    r->point_size = 4;
                    const enum mesa_prim mode = cull_modes[m];
                    c->refusal = NULL;
                    CHECK(draw_supported(c, mode) && !c->refusal);
                    struct sgx535_isp_state isp = {.front_ccw = !cw, .colormask = 15};
                    struct sgx535_isp_words words;
                    polygon_mode_isp(r, &isp);
                    CHECK(sgx535_isp_words(SGX_USE_SGX535, &isp, &words));
                    CHECK(words.ispa == (point ? 0x31d30200u : 0x01d28200u));
                    CHECK(!words.two_sided);
                    CHECK(mte_cull(r->cull_face, r->front_ccw) ==
                          (side != cw ? POULSBACK_FRAME_CULL_CW : POULSBACK_FRAME_CULL_CCW));
                    /* The window, then a bottom-up FBO, where st inverts GL's front_ccw: the
                     * word is that of the window's other front face. Each without stencil,
                     * one-sided, then two-sided (GL's back face its own ISPC), built by the
                     * driver's own DSA mapping: the cull word is unchanged, the outline
                     * object sits on both sides, and the side the cull keeps (1 drops ISPA's,
                     * 2 BF-ISPA's) carries the surviving GL face's reference. */
                    for (unsigned fbo = 0; fbo < 2; ++fbo) {
                        const bool ccw = fbo ? cw : !cw;
                        const uint32_t cull = side == ccw ? 1u : 2u;
                        r->front_ccw = ccw;
                        c->viewport.scale[1] = fbo ? 32 : -32;
                        CHECK(mte_cull(r->cull_face, r->front_ccw) ==
                              (cull == 1u ? POULSBACK_FRAME_CULL_CW : POULSBACK_FRAME_CULL_CCW));
                        for (unsigned sides = 0; sides <= 2; ++sides) {
                            struct pipe_depth_stencil_alpha_state *z = &states[DEPTH].u.depth;
                            memset(z->stencil, 0, sizeof(z->stencil));
                            z->stencil[0] = (struct pipe_stencil_state){
                                .enabled = sides > 0, .func = PIPE_FUNC_EQUAL, .valuemask = 0xff};
                            z->stencil[1] = (struct pipe_stencil_state){.enabled = sides == 2,
                                                                        .func = PIPE_FUNC_NOTEQUAL,
                                                                        .valuemask = 0xff};
                            c->stencil_ref = (struct pipe_stencil_ref){{0x11, 0x22}};
                            c->state_serial++;
                            c->refusal = NULL;
                            CHECK(draw_supported(c, mode) && !c->refusal);
                            const struct poulsback_fragment_state *packed =
                                poulsback_context_fragment_state(c, false);
                            CHECK(packed);
                            struct sgx535_isp_state zs = packed->isp;
                            struct sgx535_isp_words zw;
                            polygon_mode_isp(r, &zs);
                            CHECK(sgx535_isp_words(SGX_USE_SGX535, &zs, &zw));
                            CHECK(zw.has_ispc == (sides > 0) && zw.two_sided == (sides == 2));
                            CHECK((zw.ispa & 0xf0078000u) == (words.ispa & 0xf0078000u));
                            if (sides == 2) {
                                const uint32_t kept = cull == 1u ? zw.bf_ispa : zw.ispa;
                                CHECK((zw.bf_ispa & 0xf0078000u) == (words.ispa & 0xf0078000u));
                                CHECK((kept & 0xffu) == (side ? 0x11u : 0x22u));
                            } else if (sides == 1) {
                                CHECK((zw.ispa & 0xffu) == 0x11u);
                            }
                        }
                        memset(states[DEPTH].u.depth.stencil, 0,
                               sizeof(states[DEPTH].u.depth.stencil));
                    }
                    r->front_ccw = !cw;
                    c->viewport.scale[1] = -32;
                    c->state_serial++;
                    r->fill_back = point ? LINE : POINT;
                    r->point_size = 1;
                    c->refusal = NULL;
                    CHECK(!draw_supported(c, mode) && !strcmp(c->refusal, cull_refusal));
                    r->fill_back = r->fill_front;
                    r->clip_plane_enable = 1;
                    c->refusal = NULL;
                    CHECK(!draw_supported(c, mode) && !strcmp(c->refusal, clip_refusal));
                }
    c->fb.zsbuf.format = PIPE_FORMAT_NONE;

    /* Faces that differ share one two-sided list in a CCW window without stencil or offset, a POINT
     * face only of size and line width 1 on triangles and quads, and go as a pair for each
     * primitive in any other state. */
    c->fb.zsbuf.format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    static const unsigned faces[][2] = {{LINE, FILL},  {FILL, LINE},  {POINT, FILL},
                                        {FILL, POINT}, {POINT, LINE}, {LINE, POINT}};
    static const enum mesa_prim prims_of_faces[] = {
        MESA_PRIM_TRIANGLES,    MESA_PRIM_QUADS,      MESA_PRIM_TRIANGLE_STRIP,
        MESA_PRIM_TRIANGLE_FAN, MESA_PRIM_QUAD_STRIP, MESA_PRIM_POLYGON};
    for (unsigned i = 0; i < ARRAY_SIZE(faces) * ARRAY_SIZE(prims_of_faces); i++) {
        const unsigned *face = faces[i / ARRAY_SIZE(prims_of_faces)];
        const enum mesa_prim mode = prims_of_faces[i % ARRAY_SIZE(prims_of_faces)];
        const bool point = face[0] == POINT || face[1] == POINT;
        struct pipe_stencil_state *stencil = states[DEPTH].u.depth.stencil;
        *r = plain;
        r->fill_front = face[0], r->fill_back = face[1];
        r->point_size = r->line_width = 1.0f;
        c->refusal = NULL;
        CHECK(draw_supported(c, mode) &&
              polygon_pair(c, mode) == (point
                                            ? mode != MESA_PRIM_TRIANGLES && mode != MESA_PRIM_QUADS
                                            : mode == MESA_PRIM_POLYGON));
        for (unsigned side = 0; side < 2; side++) {
            stencil[side].enabled = true;
            CHECK(draw_supported(c, mode) && polygon_pair(c, mode));
            stencil[side].enabled = false;
        }
        r->front_ccw = false;
        CHECK(draw_supported(c, mode) && polygon_pair(c, mode));
        r->front_ccw = true;
        c->viewport.scale[1] = 32;
        CHECK(draw_supported(c, mode) && polygon_pair(c, mode));
        c->viewport.scale[1] = -32;
        for (unsigned wide = 0; wide < 2; wide++) {
            r->point_size = wide ? 1.0f : 2.0f, r->line_width = wide ? 2.0f : 1.0f;
            CHECK(draw_supported(c, mode) &&
                  polygon_pair(c, mode) == (point || mode == MESA_PRIM_POLYGON));
        }
        CHECK(!c->refusal && !polygon_pair(c, MESA_PRIM_LINES) &&
              !polygon_pair(c, MESA_PRIM_POINTS));
        r->fill_back = r->fill_front;
        CHECK(!polygon_pair(c, mode));
    }
    c->fb.zsbuf.format = PIPE_FORMAT_NONE;
    /* a program that reads gl_PointCoord in POINT mode */
    {
        nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT,
                                                       &(nir_shader_compiler_options){0}, "pntc");
        b.shader->info.inputs_read = VARYING_BIT_PNTC;
        states[FS].u.fs.nir = b.shader;
        *r = plain;
        r->fill_front = r->fill_back = POINT;
        c->refusal = NULL;
        CHECK(!draw_supported(c, MESA_PRIM_TRIANGLES) && !strcmp(c->refusal, point_refusal));
        r->fill_front = r->fill_back = LINE;
        c->refusal = NULL;
        CHECK(draw_supported(c, MESA_PRIM_TRIANGLES) && !c->refusal);
        states[FS].u.fs.nir = NULL;
        ralloc_free(b.shader);
    }
    /* The words of the four width-one POINT mixes in one two-sided list, and what is refused. */
    {
        static const struct {
            unsigned front, back;
            uint32_t ispa, bf_ispa;
        } mixes[] = {{POINT, FILL, 0x01d00a00u, 0x01d30b00u},
                     {FILL, POINT, 0x01d30a00u, 0x01d00b00u},
                     {POINT, LINE, 0x01d28a00u, 0x01d30b00u},
                     {LINE, POINT, 0x01d30a00u, 0x01d28b00u}};
        nir_builder b = nir_builder_init_simple_shader(
            MESA_SHADER_FRAGMENT, &(nir_shader_compiler_options){0}, "pntc-mix");
        b.shader->info.inputs_read = VARYING_BIT_PNTC;
        for (unsigned i = 0; i < ARRAY_SIZE(mixes); ++i)
            for (unsigned quad = 0; quad < 2; ++quad) {
                *r = plain;
                r->fill_front = mixes[i].front, r->fill_back = mixes[i].back;
                r->point_size = r->line_width = 1.0f;
                enum mesa_prim prim = quad ? MESA_PRIM_QUADS : MESA_PRIM_TRIANGLES;
                c->refusal = NULL;
                CHECK(draw_supported(c, prim) && !c->refusal);
                struct sgx535_isp_state isp = {.front_ccw = true, .colormask = 15};
                struct sgx535_isp_words words;
                polygon_mode_isp(r, &isp);
                CHECK(sgx535_isp_words(SGX_USE_SGX535, &isp, &words) && words.two_sided);
                CHECK(words.ispa == mixes[i].ispa && words.bf_ispa == mixes[i].bf_ispa &&
                      words.ispb == 0xf0u && words.bf_ispb == 0xf0u &&
                      words.bf_ispc == 0x0e000000u);
                r->point_size_per_vertex = true;
                c->refusal = NULL;
                CHECK(!draw_supported(c, prim) && !strcmp(c->refusal, point_refusal));
                r->point_size_per_vertex = false;
                r->point_quad_rasterization = r->sprite_coord_enable = true;
                c->refusal = NULL;
                CHECK(!draw_supported(c, prim) && !strcmp(c->refusal, point_refusal));
                r->point_quad_rasterization = r->sprite_coord_enable = false;
                states[FS].u.fs.nir = b.shader;
                c->refusal = NULL;
                CHECK(!draw_supported(c, prim) && !strcmp(c->refusal, point_refusal));
                states[FS].u.fs.nir = NULL;
                r->poly_stipple_enable = true;
                c->refusal = NULL;
                CHECK(draw_supported(c, prim) == (mixes[i].front != FILL && mixes[i].back != FILL));
                r->poly_stipple_enable = false;
                r->clip_plane_enable = 1;
                c->refusal = NULL;
                CHECK(!draw_supported(c, prim) && !strcmp(c->refusal, clip_refusal));
                r->clip_plane_enable = 0;
                r->cull_face = mixes[i].front == POINT ? PIPE_FACE_BACK : PIPE_FACE_FRONT;
                c->refusal = NULL;
                CHECK(!draw_supported(c, prim));
                r->cull_face = PIPE_FACE_NONE;
                if (mixes[i].front == LINE || mixes[i].back == LINE) {
                    r->line_smooth = true;
                    c->refusal = NULL;
                    CHECK(draw_supported(c, prim) && !c->refusal);
                    r->line_smooth = false, r->line_stipple_enable = true;
                    c->refusal = NULL;
                    CHECK(!draw_supported(c, prim) && !strcmp(c->refusal, line_refusal));
                }
            }
        ralloc_free(b.shader);
    }
    /* per-vertex edge flags: st's extra input exists only while the mode makes them matter */
    {
        struct poulsback_vertex_shader *flags = edge_flag_program(1),
                                       *plain_vs = edge_flag_program(0),
                                       *computed = edge_flag_program(2);
        CHECK(flags && plain_vs && computed && poulsback_vertex_shader_edge_flags(flags) &&
              !poulsback_vertex_shader_edge_flags(plain_vs));
        *r = plain;
        r->fill_front = r->fill_back = LINE;
        states[VS].u.vs.gpu = flags;
        c->refusal = NULL;
        CHECK(draw_supported(c, MESA_PRIM_TRIANGLES) && !c->refusal);
        c->refusal = NULL;
        CHECK(draw_supported(c, MESA_PRIM_QUADS) && !c->refusal);
        c->refusal = NULL;
        CHECK(draw_supported(c, MESA_PRIM_POLYGON) && !c->refusal);
        states[VS].u.vs.gpu = computed;
        c->refusal = NULL;
        CHECK(!draw_supported(c, MESA_PRIM_TRIANGLES) &&
              !strcmp(c->refusal, "per-vertex edge flags"));
        c->refusal = NULL;
        CHECK(!draw_supported(c, MESA_PRIM_QUADS) && !strcmp(c->refusal, "per-vertex edge flags"));
        c->refusal = NULL;
        CHECK(!draw_supported(c, MESA_PRIM_POLYGON) &&
              !strcmp(c->refusal, "per-vertex edge flags"));
        states[VS].u.vs.gpu = flags;
        r->fill_back = FILL;
        c->refusal = NULL;
        CHECK(draw_supported(c, MESA_PRIM_TRIANGLES) && draw_supported(c, MESA_PRIM_POLYGON) &&
              !c->refusal);
        r->fill_front = POINT;
        r->fill_back = FILL;
        r->point_size = r->line_width = 1.0f;
        c->refusal = NULL;
        CHECK(!draw_supported(c, MESA_PRIM_TRIANGLES) &&
              !strcmp(c->refusal, "per-vertex edge flags"));
        r->fill_front = r->fill_back = POINT;
        c->refusal = NULL;
        CHECK(!draw_supported(c, MESA_PRIM_TRIANGLES) &&
              !strcmp(c->refusal, "per-vertex edge flags"));
        c->refusal = NULL;
        CHECK(!draw_supported(c, MESA_PRIM_QUADS) && !strcmp(c->refusal, "per-vertex edge flags"));
        /* a strip's and a fan's edges are all boundaries, whatever the flags say */
        for (unsigned mode = POINT; mode >= LINE; mode--) {
            r->fill_front = r->fill_back = mode;
            states[VS].u.vs.gpu = mode == POINT ? flags : computed;
            c->refusal = NULL;
            CHECK(draw_supported(c, MESA_PRIM_TRIANGLE_STRIP) &&
                  draw_supported(c, MESA_PRIM_TRIANGLE_FAN) &&
                  draw_supported(c, MESA_PRIM_QUAD_STRIP) && !c->refusal);
        }
        states[VS].u.vs.gpu = plain_vs;
        c->refusal = NULL;
        CHECK(draw_supported(c, MESA_PRIM_TRIANGLE_STRIP) && !c->refusal);
        states[VS].u.vs.gpu = NULL;
        poulsback_vertex_shader_destroy(flags);
        poulsback_vertex_shader_destroy(plain_vs);
        poulsback_vertex_shader_destroy(computed);
    }
    /* each face's object and width: LINE the line width, POINT the point size, rounded, 1 to 16
     * pixels (ISPA 31:28 = pixels - 1); FILL the triangle's, width 0; the back's own only when
     * the faces differ */
    *r = plain;
    r->line_width = 3, r->point_size = 4;
    check_objects(r, LINE, LINE, SGX535_ISP_LINETRI, 2, 0, 0);
    check_objects(r, POINT, POINT, SGX535_ISP_POINTTRI, 3, 0, 0);
    check_objects(r, LINE, FILL, SGX535_ISP_LINETRI, 2, SGX535_ISP_TRIANGLES, 0);
    check_objects(r, FILL, LINE, SGX535_ISP_TRIANGLES, 0, SGX535_ISP_LINETRI, 2);
    {
        struct sgx535_isp_state isp = {.front_ccw = true, .colormask = 15};
        struct sgx535_isp_words words;
        r->line_width = 1;
        polygon_mode_isp(r, &isp);
        CHECK(sgx535_isp_words(SGX_USE_SGX535, &isp, &words));
        CHECK(words.ispa == 0x01d28a00u && words.bf_ispa == 0x01d00b00u);
        CHECK(words.ispb == 0xf0u && words.bf_ispb == 0xf0u && words.bf_ispc == 0x0e000000u &&
              words.two_sided);
        r->line_width = 3;
    }
    check_objects(r, FILL, FILL, SGX535_ISP_TRIANGLES, 0, 0, 0);
    r->line_width = 1, r->point_size = 1;
    check_objects(r, LINE, LINE, SGX535_ISP_LINETRI, 0, 0, 0);
    check_objects(r, POINT, POINT, SGX535_ISP_POINTTRI, 0, 0, 0);
    r->line_width = 40, r->point_size = 2.4f;
    check_objects(r, LINE, POINT, SGX535_ISP_LINETRI, 15, SGX535_ISP_POINTTRI, 1);
    /* A single culled non-fill face may use the already supported fill path.
     * Enumerate all modes and culls, including both GL winding conventions. */
    const unsigned fills[] = {FILL, LINE, POINT};
    const unsigned culls[] = {PIPE_FACE_NONE, PIPE_FACE_FRONT, PIPE_FACE_BACK,
                              PIPE_FACE_FRONT_AND_BACK};
    for (unsigned a = 0; a < ARRAY_SIZE(fills); ++a)
        for (unsigned b = 0; b < ARRAY_SIZE(fills); ++b)
            for (unsigned d = 0; d < ARRAY_SIZE(culls); ++d)
                for (unsigned cw = 0; cw < 2; ++cw) {
                    *r = plain;
                    r->fill_front = fills[a], r->fill_back = fills[b];
                    r->cull_face = culls[d], r->front_ccw = cw;
                    const bool fill_only =
                        (a == 0 && b == 0) || (d == 1 && b == 0) || (d == 2 && a == 0);
                    CHECK(poulsback_polygon_fill_only(r) == fill_only);
                    if (fill_only) {
                        struct sgx535_isp_state isp = {0};
                        polygon_mode_isp(r, &isp);
                        CHECK(isp.object == SGX535_ISP_TRIANGLES && !isp.width && !isp.back_own &&
                              !isp.back_object && !isp.back_width);
                        c->refusal = NULL;
                        CHECK(draw_supported(c, MESA_PRIM_TRIANGLES) && !c->refusal);
                    }
                }
    /* Points and lines, one pixel or wide, go into a depth-only framebuffer as triangles do: its
     * private sink is an ordinary colour target, and the ISP object follows the primitive alone.
     * draw() passes each to the next answer it gives a triangle draw (here: no GPU program). */
    {
        static const enum mesa_prim shapes[] = {MESA_PRIM_POINTS, MESA_PRIM_LINES,
                                                MESA_PRIM_LINE_STRIP, MESA_PRIM_LINE_LOOP,
                                                MESA_PRIM_TRIANGLES};
        const struct pipe_draw_start_count_bias d = {0, 4, 0};
        CHECK(poulsback_context_depth_only(c));
        for (unsigned wide = 0; wide < 2; wide++)
            for (unsigned i = 0; i < ARRAY_SIZE(shapes); i++) {
                const struct pipe_draw_info info = {.mode = shapes[i], .instance_count = 1};
                *r = plain;
                r->line_width = r->point_size = wide ? 4.0f : 1.0f;
                c->refusal = NULL;
                CHECK(draw_supported(c, shapes[i]) && !c->refusal);
                draw(&c->base, &info, 0, NULL, &d, 1);
                CHECK(!c->error && c->refusal &&
                      !strcmp(c->refusal, "no vertex program for the GPU"));
            }
        /* an adjacency primitive meets the refusal it meets on a colour target */
        const struct pipe_draw_info adjacency = {.mode = MESA_PRIM_LINES_ADJACENCY,
                                                 .instance_count = 1};
        draw(&c->base, &adjacency, 0, NULL, &d, 1);
        CHECK(!c->error && c->refusal &&
              !strcmp(c->refusal,
                      "instancing, or a primitive other than points, lines or triangles"));
        c->refusal = NULL;
    }
    /* A frame without depth (a colour target, here a volume slice, and no depth buffer) sends no
     * depth clear (poulsback_frame_end), so it admits no depth test, depth write or stencil. */
    {
        static struct pipe_resource volume = {.target = PIPE_TEXTURE_3D,
                                              .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                              .width0 = 64,
                                              .height0 = 64,
                                              .depth0 = 1};
        struct pipe_depth_stencil_alpha_state *z = &states[DEPTH].u.depth;
        static const char *const refusals[] = {
            "depth without a depth buffer", "depth without a depth buffer",
            "stencil without a stencil buffer", "stencil without a stencil buffer"};
        *r = plain;
        memset(z, 0, sizeof(*z));
        c->fb.nr_cbufs = 1;
        c->fb.cbufs[0] =
            (struct pipe_surface){.texture = &volume, .format = PIPE_FORMAT_B8G8R8A8_UNORM};
        c->fb.zsbuf = (struct pipe_surface){0};
        c->refusal = NULL;
        CHECK(!poulsback_context_depth_only(c) && bound_state_supported(c) && !c->refusal);
        for (unsigned i = 0; i < ARRAY_SIZE(refusals); i++) {
            memset(z, 0, sizeof(*z));
            if (i == 0)
                z->depth_enabled = 1;
            else if (i == 1)
                z->depth_writemask = 1;
            else
                z->stencil[i - 2].enabled = 1;
            c->refusal = NULL;
            CHECK(!bound_state_supported(c) && c->refusal && !strcmp(c->refusal, refusals[i]));
        }
        /* With a depth buffer a draw needs its contents: there, or loaded by the frame's plan. */
        static struct pipe_resource depth = {.target = PIPE_TEXTURE_2D,
                                             .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                                             .width0 = 64,
                                             .height0 = 64,
                                             .depth0 = 1};
        memset(z, 0, sizeof(*z));
        c->fb.zsbuf = (struct pipe_surface){.texture = &depth, .format = depth.format};
        c->supported.valid = c->scene_depth_ready = false;
        c->refusal = NULL;
        CHECK(!state_supported(c, false) && c->refusal &&
              !strcmp(c->refusal, "an unsupported depth buffer"));
        CHECK(state_supported(c, true));
        c->scene_depth_ready = true;
        CHECK(state_supported(c, false));
    }
    free(c);
    printf("poulsback-raster-state: %u checks\n", checks);
    return 0;
}

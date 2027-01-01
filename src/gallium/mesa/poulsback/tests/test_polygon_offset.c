// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What gpu_fragment_bind sends for a polygon offset: factor and units in ISPB's two fields of 5
 * bits, and a step of the depth buffer for each unit as a move of the depth in the draw's six
 * viewport words; no units send the words of a draw without an offset. Units keep their order to a
 * million and past it. Both signs, fractions, tiny and huge units; the window, a depth
 * range, one turned round, a bottom-up target and a 16-bit depth buffer; points and lines, outlines
 * and a pair of faces; and the draws after one with an offset. No GPU, GL or device.
 *
 * usage: poulsback-polygon-offset */
#include "poulsback_context.c"
#include "nir_builder.h"
#include <float.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

uint64_t __wrap_poulsback_ws_render_open_frame(const struct poulsback_ws_render *r);
uint64_t __wrap_poulsback_ws_render_open_frame(const struct poulsback_ws_render *r)
{
    CHECK(!r);
    return 0;
}

static struct poulsback_fragment *fragment(enum sgx_use_core core)
{
    static const nir_shader_compiler_options options = {0};
    const char *refusal = NULL;
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_FRAGMENT, &options, "offset");
    nir_store_output(&b, nir_imm_vec4(&b, 0, 1, 0, 1), nir_imm_int(&b, 0), .write_mask = 15,
                     .src_type = nir_type_float32,
                     .io_semantics = {.location = FRAG_RESULT_DATA0, .num_slots = 1});
    b.shader->info.io_lowered = true;
    struct poulsback_fragment *f = poulsback_fragment_create(core, b.shader, &refusal);
    CHECK(f && !refusal);
    ralloc_free(b.shader);
    return f;
}

static struct pipe_screen screen;
static struct state states[STATE_KINDS];
static struct pipe_resource colour = {.format = PIPE_FORMAT_B8G8R8A8_UNORM},
                            depth = {.format = PIPE_FORMAT_Z24_UNORM_S8_UINT};
static struct poulsback_context *c;
static struct pipe_rasterizer_state *const r = &states[RASTER].u.raster;

/* The bound viewport's depth: near and far as glDepthRange takes them. */
static void range(float near, float far)
{
    c->viewport.scale[2] = (far - near) / 2, c->viewport.translate[2] = (near + far) / 2;
}
static void offset(bool on, float factor, float units)
{
    r->offset_tri = on, r->offset_scale = factor, r->offset_units = units;
}

/* What a draw sends: whether it has viewport words, their depth, and ISPB's two fields. */
static struct sent {
    bool own;
    float t, s;
    int factor, units;
    uint32_t ispb;
    uint8_t wants;
} d;
static int field(uint32_t ispb, unsigned at)
{
    const int v = (int)(ispb >> at & 31u);
    return v > 15 ? v - 32 : v;
}
static void send(enum mesa_prim mode, unsigned face)
{
    const struct pipe_viewport_state before = c->viewport;
    const struct pipe_draw_info info = {.mode = mode};
    struct poulsback_fragment_texture none[SGX535_FS_MAX_SAMPLERS];
    const char *refusal = NULL;
    uint8_t wants = 0;
    bool dirty;
    memset(none, 0, sizeof(none));
    c->state_serial++;
    const struct poulsback_frame_fragment *f =
        gpu_fragment_bind(c, &info, none, false, false, 0, face, 0, &wants, &dirty, &refusal);
    CHECK(f && !refusal);
    /* blits and later draws read the context's viewport */
    CHECK(!memcmp(&before, &c->viewport, sizeof(before)));
    d = (struct sent){.own = f->has_viewport,
                      .factor = field(f->isp[1], 20),
                      .units = field(f->isp[1], 15),
                      .ispb = f->isp[1],
                      .wants = wants};
    if (!d.own)
        return;
    /* x and y are the bound viewport's */
    for (unsigned i = 0; i < 2; i++)
        CHECK(!memcmp(&f->viewport[2 * i], &before.translate[i], 4) &&
              !memcmp(&f->viewport[2 * i + 1], &before.scale[i], 4));
    memcpy(&d.t, &f->viewport[4], 4);
    memcpy(&d.s, &f->viewport[5], 4);
}
/* Whether the draw sent the bound viewport's depth moved by MOVE, and FACTOR and UNITS in ISPB. */
static bool moved(float move, int factor, int units)
{
    return d.own && d.t == c->viewport.translate[2] + move && d.s == c->viewport.scale[2] &&
           d.factor == factor && d.units == units;
}
/* Whether the draw sent no viewport, the window's, and FACTOR and UNITS in ISPB. */
static bool window(int factor, int units)
{
    return !d.own && d.factor == factor && d.units == units;
}
#define STEPS(n) ((float)(n) / 16777216.0f)

/* One program and one state object for all: nothing kept from the draw before may stay. */
static void triangles(void)
{
    static const struct {
        float factor, units, move;
        int field, units_field;
    } rows[] = {/* what the field holds, cast toward zero, and a step a unit */
                {1, 1, STEPS(1), 1, 1},
                {1, 0, 0, 1, 0},
                {-1, -2, STEPS(-2), -1, -2},
                {1.5f, 14.9f, STEPS(14.9f), 1, 14},
                {-0.5f, -15.5f, STEPS(-15.5f), 0, -15},
                {0, -.9f, STEPS(-.9f), 0, 0},
                {0, FLT_MIN, STEPS(FLT_MIN), 0, 0},
                {2, 15, STEPS(15), 2, 15},
                {-3, -16, STEPS(-16), -3, -16},
                /* past the field */
                {0, 16, STEPS(16), 0, 15},
                {0, -17, STEPS(-17), 0, -16},
                {1.5f, 50, STEPS(50), 1, 15},
                {0, -18.5f, STEPS(-18.5f), 0, -16},
                {0, -600, STEPS(-600), 0, -16},
                {-99, -1200, STEPS(-1200), -16, -16},
                /* by the whole range at most */
                {0, 1e30f, 1, 0, 15},
                {15, -1e30f, -1, 15, -16},
                {0, FLT_MAX, 1, 0, 15},
                {0, -FLT_MAX, -1, 0, -16}};
    static const struct {
        float near, far;
    } ranges[] = {{0, 1}, {.25f, .75f}, {1, 0}, {.5f, .5f}, {0, 0}};
    for (unsigned up = 0; up < 2; up++)
        for (unsigned v = 0; v < ARRAY_SIZE(ranges); v++)
            for (unsigned i = 0; i < ARRAY_SIZE(rows); i++) {
                c->viewport.scale[1] = up ? 32 : -32;
                range(ranges[v].near, ranges[v].far);
                offset(true, rows[i].factor, rows[i].units);
                send(i & 1u ? MESA_PRIM_TRIANGLE_STRIP : MESA_PRIM_QUADS, 0);
                /* the plain window needs no words without a move */
                CHECK(!up && !v && rows[i].move == 0
                          ? window(rows[i].field, rows[i].units_field)
                          : moved(rows[i].move, rows[i].field, rows[i].units_field));
            }
    c->viewport.scale[1] = -32;
    range(0, 1);
}

/* The whole offset at a depth from 0.5, where one unit of the field is 2^-18. */
static double whole(float units)
{
    offset(true, 0, units);
    send(MESA_PRIM_TRIANGLES, 0);
    return d.units / 262144.0 + (d.own ? (double)d.t - (double)c->viewport.translate[2] : 0);
}
/* By the words sent, more units never move a surface less, over the field's ends too, and whole
 * units past them always move it more. */
static void order(void)
{
    static const enum pipe_format formats[] = {PIPE_FORMAT_Z24_UNORM_S8_UINT,
                                               PIPE_FORMAT_Z24X8_UNORM, PIPE_FORMAT_Z16_UNORM};
    for (unsigned k = 0; k < ARRAY_SIZE(formats); k++) {
        const bool z16 = formats[k] == PIPE_FORMAT_Z16_UNORM;
        c->fb.zsbuf.format = depth.format = formats[k];
        offset(true, 0, 17);
        send(MESA_PRIM_TRIANGLES, 0);
        CHECK(moved(z16 ? 17 / 65536.0f : STEPS(17), 0, 15));
        for (int sign = -1; sign <= 1; sign += 2) {
            double last = 0;
            for (unsigned quarter = 1; quarter <= 200; quarter++) {
                const double now = sign * whole((float)sign * (float)quarter / 4);
                CHECK(now >= last);
                last = now;
            }
            for (unsigned u = 51; u <= 1000000; u += 1 + u / 64) {
                const double now = sign * whole((float)sign * (float)u);
                CHECK(now > last || (z16 && now == 1 + (sign < 0 ? 16 : 15) / 262144.0));
                last = now;
            }
        }
    }
    c->fb.zsbuf.format = depth.format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
}

/* Each change alone, between draws of the same program. */
static void next_draws(void)
{
    offset(true, 1, -600);
    send(MESA_PRIM_TRIANGLES, 0);
    CHECK(moved(STEPS(-600), 1, -16));
    r->offset_units = -601;
    send(MESA_PRIM_TRIANGLES, 0);
    CHECK(moved(STEPS(-601), 1, -16));
    /* a step of a 16-bit depth buffer is 2^-16 */
    c->fb.zsbuf.format = depth.format = PIPE_FORMAT_Z16_UNORM;
    send(MESA_PRIM_TRIANGLES, 0);
    CHECK(moved(-601 / 65536.0f, 1, -16));
    r->offset_units = 16;
    send(MESA_PRIM_TRIANGLES, 0);
    CHECK(moved(16 / 65536.0f, 1, 15));
    c->fb.zsbuf.format = depth.format = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    send(MESA_PRIM_TRIANGLES, 0);
    CHECK(moved(STEPS(16), 1, 15));
    range(1, 0);
    send(MESA_PRIM_TRIANGLES, 0);
    CHECK(moved(STEPS(16), 1, 15) && d.s == -.5f);
    range(0, 1);
    /* units that fit; none, and no offset: the window's own viewport again */
    r->offset_units = 15;
    send(MESA_PRIM_TRIANGLES, 0);
    CHECK(moved(STEPS(15), 1, 15));
    r->offset_units = 0;
    send(MESA_PRIM_TRIANGLES, 0);
    CHECK(window(1, 0));
    offset(false, 1, -600);
    send(MESA_PRIM_TRIANGLES, 0);
    CHECK(window(0, 0));
    range(.25f, .75f);
    send(MESA_PRIM_TRIANGLES, 0);
    CHECK(moved(0, 0, 0));
    range(0, 1);
}

/* GL's three enables belong to polygons, each to a polygon mode. */
static void kinds(void)
{
    static const enum mesa_prim others[] = {MESA_PRIM_POINTS, MESA_PRIM_LINES, MESA_PRIM_LINE_STRIP,
                                            MESA_PRIM_LINE_LOOP};
    offset(true, 1, -600);
    r->offset_line = r->offset_point = 1;
    for (unsigned i = 0; i < ARRAY_SIZE(others); i++) {
        send(others[i], 0);
        CHECK(window(0, 0));
    }
    for (unsigned mode = PIPE_POLYGON_MODE_LINE; mode <= PIPE_POLYGON_MODE_POINT; mode++)
        for (unsigned ccw = 0; ccw < 2; ccw++) {
            r->fill_front = r->fill_back = mode, r->front_ccw = ccw;
            /* the enables of the other two modes */
            r->offset_tri = 1, r->offset_line = mode != PIPE_POLYGON_MODE_LINE;
            r->offset_point = mode != PIPE_POLYGON_MODE_POINT;
            send(MESA_PRIM_TRIANGLES, 0);
            CHECK(window(0, 0));
            /* and its own alone */
            r->offset_tri = 0, r->offset_line = mode == PIPE_POLYGON_MODE_LINE;
            r->offset_point = mode == PIPE_POLYGON_MODE_POINT;
            send(MESA_PRIM_TRIANGLES, 0);
            CHECK(moved(STEPS(-600), 1, -16));
        }
    r->front_ccw = 1, r->offset_point = 0;
    /* a pair is two draws: the filled face has the offset, or the outlined one, or each */
    for (unsigned front = 0; front < 2; front++)
        for (unsigned filled = 0; filled < 2; filled++) {
            r->fill_front = front ? PIPE_POLYGON_MODE_FILL : PIPE_POLYGON_MODE_LINE;
            r->fill_back = front ? PIPE_POLYGON_MODE_LINE : PIPE_POLYGON_MODE_FILL;
            r->offset_tri = filled, r->offset_line = !filled;
            CHECK(polygon_pair(c, MESA_PRIM_TRIANGLES));
            send(MESA_PRIM_TRIANGLES, PIPE_FACE_FRONT);
            CHECK(front == filled ? moved(STEPS(-600), 1, -16) : window(0, 0));
            send(MESA_PRIM_TRIANGLES, PIPE_FACE_BACK);
            CHECK(front == filled ? window(0, 0) : moved(STEPS(-600), 1, -16));
            r->offset_tri = r->offset_line = 1;
            CHECK(polygon_pair(c, MESA_PRIM_TRIANGLES));
            send(MESA_PRIM_TRIANGLES, PIPE_FACE_FRONT);
            CHECK(moved(STEPS(-600), 1, -16));
            send(MESA_PRIM_TRIANGLES, PIPE_FACE_BACK);
            CHECK(moved(STEPS(-600), 1, -16));
        }
    r->fill_front = r->fill_back = PIPE_POLYGON_MODE_FILL, r->offset_line = 0;
}

/* The SGX545's draw only says that it has an offset, which an object before it brings. */
static void sgx545(void)
{
    c->core = SGX_USE_SGX545;
    states[FS].u.fs.backend = fragment(SGX_USE_SGX545);
    offset(true, 1.5f, 50);
    send(MESA_PRIM_TRIANGLES, 0);
    CHECK(!d.own && d.ispb == (0xf0u | 1u << 23) && d.wants == POULSBACK_WANTS_OFFSET);
    send(MESA_PRIM_LINES, 0);
    CHECK(!d.own && !(d.ispb >> 16) && !d.wants);
    offset(false, 1.5f, 50);
    send(MESA_PRIM_TRIANGLES, 0);
    CHECK(!d.own && d.ispb == 0xf0 && !d.wants);
    poulsback_fragment_destroy(states[FS].u.fs.backend);
}

int main(void)
{
    c = calloc(1, sizeof(*c));
    CHECK(c);
    c->base.screen = &screen;
    c->fb.width = c->fb.height = 64;
    c->fb.nr_cbufs = 1;
    c->fb.cbufs[0] = (struct pipe_surface){.texture = &colour, .format = colour.format};
    c->fb.zsbuf = (struct pipe_surface){.texture = &depth, .format = depth.format};
    c->viewport = (struct pipe_viewport_state){.scale = {32, -32, .5f}, .translate = {32, 32, .5f}};
    for (unsigned k = 0; k < STATE_KINDS; k++)
        c->bound[k] = &states[k];
    states[FS].kind = FS;
    states[FS].u.fs.backend = fragment(SGX_USE_SGX535);
    states[DEPTH].u.depth.depth_enabled = states[DEPTH].u.depth.depth_writemask = 1;
    states[DEPTH].u.depth.depth_func = PIPE_FUNC_LESS;
    states[BLEND].u.blend.rt[0].colormask = PIPE_MASK_RGBA;
    *r = (struct pipe_rasterizer_state){.depth_clip_near = 1,
                                        .depth_clip_far = 1,
                                        .front_ccw = 1,
                                        .line_width = 1,
                                        .point_size = 1};
    triangles();
    order();
    next_draws();
    kinds();
    poulsback_fragment_destroy(states[FS].u.fs.backend);
    sgx545();
    free(c);
    printf("poulsback-polygon-offset: %u checks\n", checks);
    return 0;
}

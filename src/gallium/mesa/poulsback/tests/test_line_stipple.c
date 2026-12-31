// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* GL_LINE_STIPPLE (docs/internals/mesa/draw-state.md#line-stipple) through a real GL context of the
 * locked Mesa on the product's screen, over the capability table's kernel (test_captable_kernel.c),
 * which runs no job.
 *
 * Every stippled draw becomes a list of separate lines whose corners carry the line's place in the
 * pattern. For each line that GL 2.1 makes of a draw, cut to the view volume, the fragments are
 * walked in GL's order here and each one's count is compared with what the corners' three numbers
 * give at its centre: the start again at glBegin, at each separate line and at each sub-draw of a
 * call, the run through a strip and a loop, all eight directions, the factor, thin and wide lines,
 * lines cut at each side of the view volume and at a perspective's near plane, indices, a client
 * array beside other elements, both ways a target's rows go, a wide window, a viewport past the
 * vertex range, flat colours that share an input, and the first vertex as the provoking one; ends at
 * quarters of a pixel and between two sixteenths; 32-bit indices, base vertices and an odd number of
 * vertices. The draw has the program with the pattern's discard and passes it the numbers; the rows'
 * other bytes are the application's. What cannot be placed, or has no memory, is skipped by name.
 *
 * usage: poulsback-line-stipple */
#include "test_captable.h"
#include "poulsback_context_private.h"
#include "poulsback_metrics.h"
#include "poulsback_nir.h"
#include "poulsback_public.h"
#include "poulsback_vertex.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/u_inlines.h"
#include "util/u_upload_mgr.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: %s: CHECK failed: %s\n", __FILE__, __LINE__, title, #x);       \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static const char *title = "setup";
#include "test_gl_context.h"

enum { SIZE = 256, MOST = 64, WIDE = 2560 };
static unsigned skipped, draws, calls;
static const char *skip_reason;
/* what a list goes without: the buffer of its corners, or the memory of its indices */
static enum { NOTHING, BUFFER, INDICES } without;
static bool no_malloc;
static unsigned rows_asked; /* buffers for rows */
/* of the last draw: the program that passes the numbers, and the pattern's storage */
static const struct poulsback_vertex_shader *lined;
static uint32_t pattern_bo;
static bool lined_freed;
/* the last list: its corners' numbers and the bytes before them */
static float number[2 * MOST][3];
static uint8_t bytes[2 * MOST][128];
static uint32_t row_bytes, rows_at, listed;
static struct pipe_resource *listed_in;

const char *__real_poulsback_vertex_stipple_lines(struct poulsback_context *,
                                                  const struct pipe_draw_info *, const uint8_t *,
                                                  const struct pipe_draw_start_count_bias *,
                                                  unsigned, const struct poulsback_vertex_shader *,
                                                  uint32_t, uint64_t, struct state *, uint32_t *);
const char *__wrap_poulsback_vertex_stipple_lines(struct poulsback_context *,
                                                  const struct pipe_draw_info *, const uint8_t *,
                                                  const struct pipe_draw_start_count_bias *,
                                                  unsigned, const struct poulsback_vertex_shader *,
                                                  uint32_t, uint64_t, struct state *, uint32_t *);
const char *
__wrap_poulsback_vertex_stipple_lines(struct poulsback_context *c,
                                      const struct pipe_draw_info *info, const uint8_t *modes,
                                      const struct pipe_draw_start_count_bias *d, unsigned n,
                                      const struct poulsback_vertex_shader *origin, uint32_t height,
                                      uint64_t corners, struct state *elements, uint32_t *count)
{
    const char *why = __real_poulsback_vertex_stipple_lines(c, info, modes, d, n, origin, height,
                                                            corners, elements, count);
    no_malloc = false;
    calls++;
    if (why)
        return why;
    const struct pipe_vertex_buffer *vb = &c->vb[c->vb_count];
    const struct pipe_vertex_element *last = &elements->u.ve.element[elements->u.ve.count - 1u];
    const void *data;
    size_t size;
    CHECK(*count <= corners && listed + *count <= 2 * MOST);
    CHECK(!poulsback_resource_buffer_borrow(vb->buffer.resource, &data, &size));
    CHECK(last->vertex_buffer_index == c->vb_count && last->src_stride == last->src_offset + 12u);
    CHECK(vb->buffer_offset + (size_t)*count * last->src_stride <= size);
    row_bytes = last->src_stride, rows_at = vb->buffer_offset, listed_in = vb->buffer.resource;
    CHECK(row_bytes - 12u <= sizeof(bytes[0]));
    for (uint32_t i = 0; i < *count; i++) {
        const uint8_t *row = (const uint8_t *)data + rows_at + (size_t)i * row_bytes;
        memcpy(bytes[listed + i], row, row_bytes - 12u);
        memcpy(number[listed + i], row + row_bytes - 12u, 12);
    }
    listed += *count;
    return NULL;
}
void __real_u_upload_alloc_ref(struct u_upload_mgr *, unsigned, unsigned, unsigned, unsigned *,
                               struct pipe_resource **, void **);
void __wrap_u_upload_alloc_ref(struct u_upload_mgr *, unsigned, unsigned, unsigned, unsigned *,
                               struct pipe_resource **, void **);
void __wrap_u_upload_alloc_ref(struct u_upload_mgr *u, unsigned low, unsigned size, unsigned align,
                               unsigned *offset, struct pipe_resource **out, void **map)
{
    rows_asked++;
    if (without == BUFFER) {
        pipe_resource_reference(out, NULL);
        *map = NULL;
        return;
    }
    __real_u_upload_alloc_ref(u, low, size, align, offset, out, map);
    no_malloc = without == INDICES; /* the list's rows come first */
}
void *__real_malloc(size_t);
void *__wrap_malloc(size_t);
void *__wrap_malloc(size_t bytes)
{
    return no_malloc ? NULL : __real_malloc(bytes);
}
void __real_free(void *);
void __wrap_free(void *);
void __wrap_free(void *p)
{
    lined_freed |= p && p == lined;
    __real_free(p);
}
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    skip_reason = why;
    skipped++;
    __real_poulsback_metrics_skipped(what, why);
}
static const struct poulsback_context *driver;
int __real_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *, const poulsback_frame_shape *,
                                        const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *, const poulsback_frame_shape *,
                                        const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_ws_render_draw_gpu(struct poulsback_ws_render *r,
                                        const poulsback_frame_shape *shape,
                                        const struct poulsback_frame_gpu_draw *g)
{
    /* A twiddled target loads its old colour with a quad before the application draw. */
    if (driver && g->program == &driver->load_program) {
        CHECK(g->count == 6 && g->element_count == 2 && g->fragment &&
              g->fragment->texture_bo_count);
        return __real_poulsback_ws_render_draw_gpu(r, shape, g);
    }
    draws++;
    if (listed) { /* the program passes the last input, the numbers, to the pattern's varying */
        const struct state *ve = driver->bound[ELEMENTS], *fs = driver->bound[FS];
        const unsigned count = ve->u.ve.count;
        const struct pipe_vertex_element *last = &ve->u.ve.element[count - 1u];
        bool number_read = false;
        CHECK(fs->u.fs.stipple[1].fragment && g->fragment->texture_bo_count);
        pattern_bo = g->fragment->texture_bo[g->fragment->texture_bo_count - 1u];
        lined = driver->bound[VS]->u.vs.gpu;
        if (!driver->viewport_past || driver->wide.active) {
            CHECK(last->src_format == PIPE_FORMAT_R32G32B32_FLOAT && last->src_stride == row_bytes);
            CHECK(poulsback_vertex_shader_tc_input(driver->bound[VS]->u.vs.gpu,
                                                   POULSBACK_LINE_PATTERN) == (int)count - 1);
        }
        for (uint32_t e = 0; e < g->element_count; e++)
            number_read |= g->element[e].stride == row_bytes;
        /* flat colours are gathered from these rows once more */
        CHECK(number_read || driver->bound[RASTER]->u.raster.flatshade);
    }
    return __real_poulsback_ws_render_draw_gpu(r, shape, g);
}

/* the lines of a case: window coordinates of their ends, GL's, already cut */
struct line {
    double x0, y0, x1, y1;
    bool on; /* the count runs on from the line before */
};
static unsigned factor = 1;
static bool flipped = true; /* row 0 of the target is GL's lowest */
/* Whether an end at P lies in the pixel whose centre is C: in the open diamond
 * |x - xc| + |y - yc| < 1/2 or on one of its two corners towards larger columns and rows. */
static bool inside(const double p[2], const double c[2])
{
    const double x = p[0] - c[0], y = p[1] - c[1];
    return fabs(x) + fabs(y) < 0.5 || (x == 0.5 && y == 0) || (x == 0 && y == 0.5);
}
/* Whether the line from P to Q meets that diamond. */
static bool meets(const double p[2], const double q[2], const double c[2])
{
    const double along[2] = {q[0] - p[0], q[1] - p[1]};
    double least = 1;
    for (unsigned i = 0; i < 4; i++) { /* the distance is least at an end or beside the centre */
        const double t = i < 2          ? i
                         : along[i - 2] ? CLAMP((c[i - 2] - p[i - 2]) / along[i - 2], 0, 1)
                                        : 0;
        least = MIN2(least, fabs(p[0] + t * along[0] - c[0]) + fabs(p[1] + t * along[1] - c[1]));
    }
    return least < 0.5 - 1e-9;
}
/* Compares the listed lines with N of WANT. */
static void compare(const struct line *want, unsigned n)
{
    const double rows = driver->fb.height;
    unsigned count = 0;
    CHECK(GL(GetError)() == GL_NO_ERROR && !skipped && draws && listed == 2u * n);
    for (unsigned i = 0; i < n; i++) {
        const struct line *l = &want[i];
        const float *k = number[2 * i];
        const unsigned major = fabs(l->x1 - l->x0) >= fabs(l->y1 - l->y0) ? 0 : 1;
        const double p[2] = {l->x0, flipped ? l->y0 : rows - l->y0},
                     q[2] = {l->x1, flipped ? l->y1 : rows - l->y1};
        const int step = q[major] < p[major] ? -1 : 1;
        CHECK(!memcmp(k, number[2 * i + 1], sizeof(number[0])));
        count = l->on ? count : 0;
        /* one pixel for each step along the longer side whose middle the line crosses, whose diamond
         * it meets or in which it starts past the middle, and none where it ends (GL 2.1 3.4.1) */
        for (int at = (int)floor(p[major]) - 2 * step; step * (at - q[major]) <= 2; at += step) {
            const double middle = (at + 0.5 - p[major]) / (q[major] - p[major]);
            const double beside =
                p[1 - major] + CLAMP(middle, 0, 1) * (q[1 - major] - p[1 - major]);
            bool has = middle >= 0 && middle <= 1, ends = false;
            double c[2];
            c[major] = at + 0.5;
            for (int other = (int)floor(beside) - 2; other <= floor(beside) + 2; other++) {
                c[1 - major] = other + 0.5;
                has |= (middle < 0 && inside(p, c)) || meets(p, q, c);
                ends |= inside(q, c);
            }
            if (!has || ends)
                continue;
            c[1 - major] = floor(beside) + 0.5;
            const double along = floor(k[0] * c[0] + k[1] * (rows - c[1]) + k[2]);
            CHECK(((int)along & 15) == (int)(count / factor % 16u));
            count++;
        }
    }
}
static void begin(const char *name)
{
    GL(Flush)();
    title = name;
    skipped = draws = listed = calls = 0;
}
static void vertices(GLenum mode, const float (*v)[2], unsigned n)
{
    GL(Begin)(mode);
    for (unsigned i = 0; i < n; i++)
        GL(Vertex2fv)(v[i]);
    GL(End)();
}
static void stipple(unsigned f)
{
    factor = f;
    GL(LineStipple)((GLint)f, 0x00ff);
}

static void shapes(void)
{
    static const float star[][2] = {{100, 100}, {150, 110},      {120, 160},     {90, 140},
                                    {60, 60},   {61, 20},        {140, 21},      {140, 80},
                                    {100, 100}, {37.5f, 100.5f}, {10.5f, 90.5f}, {20.5f, 10.5f}};
    static const unsigned factors[] = {1, 2, 3, 7, 256};
    struct line want[2 * ARRAY_SIZE(star)];
    const unsigned n = ARRAY_SIZE(star);
    for (unsigned f = 0; f < ARRAY_SIZE(factors); f++)
        for (unsigned wide = 1; wide <= 5; wide += 4) {
            GL(LineWidth)((GLfloat)wide);
            stipple(factors[f]);
            for (unsigned i = 0; i < n; i++) {
                const float *a = star[i], *b = star[(i + 1) % n];
                want[i] = (struct line){a[0], a[1], b[0], b[1], i > 0};
            }
            begin("a strip");
            vertices(GL_LINE_STRIP, star, n);
            GL(Flush)();
            compare(want, n - 1);
            begin("a loop");
            vertices(GL_LINE_LOOP, star, n);
            GL(Flush)();
            compare(want, n);
            begin("separate lines");
            vertices(GL_LINES, star, n);
            GL(Flush)();
            for (unsigned i = 0; i < n / 2; i++)
                want[i] = (struct line){star[2 * i][0], star[2 * i][1], star[2 * i + 1][0],
                                        star[2 * i + 1][1], false};
            compare(want, n / 2);
            begin("the count again at each glBegin");
            vertices(GL_LINE_STRIP, star, 4);
            vertices(GL_LINE_STRIP, star + 4, 4);
            vertices(GL_LINES, star, 2);
            GL(Flush)();
            for (unsigned i = 0; i < 6; i++) {
                const float (*a)[2] = &star[i + i / 3];
                want[i] = (struct line){a[0][0], a[0][1], a[1][0], a[1][1], i % 3 > 0};
            }
            want[6] = (struct line){star[0][0], star[0][1], star[1][0], star[1][1], false};
            compare(want, 7);
        }
    GL(LineWidth)(1);
    stipple(1);
}

/* Ends at every quarter of a pixel, in both coordinates, in strips that go on in all eight
 * directions and at 45 degrees. OX and OY: the viewport's. */
static void places(float ox, float oy)
{
    static const float way[][2] = {{40, 0},   {17, 30},   {0, 40},  {-30, 30},
                                   {-40, 7},  {-20, -20}, {0, -30}, {9, -41},
                                   {30, -30}, {33, 33},   {-9, 0},  {0.5f, 0.25f}};
    enum { TURNS = ARRAY_SIZE(way) };
    for (unsigned f = 1; f <= 3; f += 2)
        for (unsigned place = 0; place < 16; place++) {
            float v[TURNS + 1][2] = {{60 + place % 4 / 4.0f, 60 + place / 4 / 4.0f}};
            struct line want[TURNS];
            for (unsigned i = 0; i < TURNS; i++) {
                /* every other corner has another place */
                const float more = i % 3 == 1 ? 0.25f : 0;
                v[i + 1][0] = v[i][0] + way[i][0] + more, v[i + 1][1] = v[i][1] + way[i][1] - more;
                want[i] = (struct line){ox + v[i][0], oy + v[i][1], ox + v[i + 1][0],
                                        oy + v[i + 1][1], i > 0};
            }
            stipple(f);
            begin("ends at quarters of a pixel");
            vertices(GL_LINE_STRIP, v, TURNS + 1);
            GL(Flush)();
            compare(want, TURNS);
        }
    stipple(1);
}

/* An end between two sixteenths of a pixel: the hardware takes the one to the right, and the one in
 * the target's higher row, which in a window is the lower one in GL. OX and OY: the viewport's. */
static void ties(float ox, float oy)
{
    static const float across[][2] = {{10.53125f, 20}, {60, 20}, {60, 30}, {10.53125f, 30}},
                       up[][2] = {{20, 10.53125f}, {20, 60}, {30, 60}, {30, 10.53125f}},
                       down[][2] = {{20, 60}, {20, 13.46875f}, {30, 13.46875f}, {30, 10}};
    const double low = flipped ? 10.5625 : 10.5, high = flipped ? 13.5 : 13.4375;
    const struct line rows[] = {{ox + 10.5625, oy + 20, ox + 60, oy + 20, false},
                                {ox + 60, oy + 20, ox + 60, oy + 30, true},
                                {ox + 60, oy + 30, ox + 10.5625, oy + 30, true}},
                      columns[] = {{ox + 20, oy + low, ox + 20, oy + 60, false},
                                   {ox + 20, oy + 60, ox + 30, oy + 60, true},
                                   {ox + 30, oy + 60, ox + 30, oy + low, true}},
                      falling[] = {{ox + 20, oy + 60, ox + 20, oy + high, false},
                                   {ox + 20, oy + high, ox + 30, oy + high, true},
                                   {ox + 30, oy + high, ox + 30, oy + 10, true}};
    begin("ends between two sixteenths, in X");
    vertices(GL_LINE_STRIP, across, 4);
    GL(Flush)();
    compare(rows, 3);
    begin("ends between two sixteenths, in Y");
    vertices(GL_LINE_STRIP, up, 4);
    GL(Flush)();
    compare(columns, 3);
    begin("ends between two sixteenths, downwards");
    vertices(GL_LINE_STRIP, down, 4);
    GL(Flush)();
    compare(falling, 3);
}

static void cuts(void)
{
    /* past each side of the viewport: the count starts where the line comes in */
    static const float v[][2] = {{-100, 50}, {60, 50}, {300, 80},   {200, 80},
                                 {20, -40},  {20, 30}, {30, 400},   {30, 200},
                                 {-90, -90}, {40, 40}, {-5000, 90}, {9000, 90}};
    static const struct line want[] = {{0, 50, 60, 50, false}, {256, 80, 200, 80, false},
                                       {20, 0, 20, 30, false}, {30, 256, 30, 200, false},
                                       {0, 0, 40, 40, false},  {0, 90, 256, 90, false}};
    static const float strip[][2] = {{10, 10}, {25, 10}, {25, -30}, {60, -30}, {60, 40}};
    static const struct line run[] = {
        {10, 10, 25, 10, false}, {25, 10, 25, 0, true}, {60, 0, 60, 40, true}};
    begin("lines past the sides");
    vertices(GL_LINES, v, ARRAY_SIZE(v));
    GL(Flush)();
    compare(want, ARRAY_SIZE(want));
    begin("a strip that leaves and comes back");
    vertices(GL_LINE_STRIP, strip, ARRAY_SIZE(strip));
    GL(Flush)();
    compare(run, ARRAY_SIZE(run));
    begin("nothing inside");
    vertices(GL_LINES, strip + 2, 2);
    GL(Flush)();
    CHECK(!skipped && !draws && calls == 1 && !listed);

    begin("a line from behind the eye");
    GL(MatrixMode)(GL_PROJECTION);
    GL(PushMatrix)();
    GL(LoadIdentity)();
    GL(Frustum)(-1, 1, -1, 1, 1, 10);
    GL(Begin)(GL_LINES);
    GL(Vertex3f)(0.0f, 0.0f, 2.0f);
    GL(Vertex3f)(2.0f, 0.0f, -3.0f);
    GL(Vertex3f)(0.5f, 0.0f, -2.0f);
    GL(Vertex3f)(0.0f, 0.5f, 3.0f);
    GL(Vertex3f)(0.0f, 0.5f, 3.0f);
    GL(Vertex3f)(0.5f, 0.0f, -2.0f);
    GL(End)();
    GL(Flush)();
    GL(PopMatrix)();
    /* the first comes into the view volume at its right side, where x = -z = 4/3; the second leaves
     * it at the near plane, at (0.4, 0.1), and the third comes in there */
    const struct line eye[] = {{SIZE, 128, 128 + 128 * 2.0 / 3.0, 128, false},
                               {160, 128, 128 + 128 * 0.4, 128 + 128 * 0.1, false},
                               {128 + 128 * 0.4, 128 + 128 * 0.1, 160, 128, false}};
    compare(eye, 3);
}

static void arrays(void)
{
    static const struct {
        GLubyte colour[4];
        float at[2], texture[2];
    } v[] = {{{1, 2, 3, 4}, {10, 10}, {0.5f, 1}},
             {{5, 6, 7, 8}, {40, 12}, {2, 3}},
             {{9, 10, 11, 12}, {60, 60}, {4, 5}},
             {{13, 14, 15, 16}, {10, 90}, {6, 7}}};
    static const GLushort index[] = {0, 1, 2, 3, 2, 0};
    static const struct line want[] = {{10, 10, 40, 12, false},
                                       {40, 12, 60, 60, true},
                                       {60, 60, 10, 90, true},
                                       {10, 90, 60, 60, true},
                                       {60, 60, 10, 10, true}};
    static const struct line parts[] = {
        {10, 10, 40, 12, false}, {40, 12, 60, 60, true}, {60, 60, 10, 90, false}};
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(EnableClientState)(GL_COLOR_ARRAY);
    GL(VertexPointer)(2, GL_FLOAT, sizeof(v[0]), v[0].at);
    GL(ColorPointer)(4, GL_UNSIGNED_BYTE, sizeof(v[0]), v[0].colour);
    begin("indices");
    GL(DrawElements)(GL_LINE_STRIP, ARRAY_SIZE(index), GL_UNSIGNED_SHORT, index);
    GL(Flush)();
    compare(want, ARRAY_SIZE(want));
    CHECK(row_bytes == 8 + 4 + 12);
    for (unsigned i = 0; i < listed; i++) { /* the application's bytes, whole */
        const unsigned from = index[i / 2 + i % 2];
        CHECK(!memcmp(bytes[i], v[from].at, 8) && !memcmp(bytes[i] + 8, v[from].colour, 4));
    }
    begin("the sub-draws of one call");
    const GLint first[] = {0, 2};
    const GLsizei count[] = {3, 2};
    GL(MultiDrawArrays)(GL_LINE_STRIP, first, count, 2);
    GL(Flush)();
    compare(parts, ARRAY_SIZE(parts));

    GL(ShadeModel)(GL_FLAT);
    begin("flat colours");
    GL(DrawArrays)(GL_LINE_STRIP, 0, 4);
    GL(Flush)();
    compare(want, 3);
    begin("the first vertex provokes");
    ((void (*)(GLenum))_mesa_glapi_get_proc_address("glProvokingVertex"))(
        GL_FIRST_VERTEX_CONVENTION);
    GL(DrawArrays)(GL_LINE_STRIP, 0, 4);
    GL(Flush)();
    compare(want, 3);
    for (unsigned i = 0; i < listed; i++)
        CHECK(!memcmp(bytes[i], v[i / 2 + i % 2].at, 8));
    ((void (*)(GLenum))_mesa_glapi_get_proc_address("glProvokingVertex"))(
        GL_LAST_VERTEX_CONVENTION);
    GL(ShadeModel)(GL_SMOOTH);
    GL(DisableClientState)(GL_COLOR_ARRAY);
    GL(DisableClientState)(GL_VERTEX_ARRAY);
}

static const float slant[][2] = {{10, 10}, {90, 30}, {20, 80}};
static const struct line slants[] = {{10, 10, 90, 30, false}, {90, 30, 20, 80, true}};
/* The lines and the vertices AT and after it in arrays of positions and of colours, the byte I
 * of whose vertex V is V + I. */
enum { FAR = 70000, AT = 69990 };
static void slanted(const struct line *want, unsigned n)
{
    compare(want, n);
    CHECK(row_bytes == 8 + 4 + 12);
    for (unsigned i = 0; i < listed; i++) {
        const uint8_t *colour = bytes[i] + 8, first = (uint8_t)(AT + i / 2 % 2 + i % 2);
        CHECK(!memcmp(bytes[i], slant[i / 2 % 2 + i % 2], 8));
        CHECK(colour[0] == first && colour[3] == (uint8_t)(first + 3u));
    }
}
static void indices(void)
{
    static float v[FAR][2];
    static GLubyte colour[FAR][4];
    static const GLuint near_ones[] = {AT, AT + 1, AT + 2}, both_ends[] = {AT, 1, AT + 2};
    static const GLushort words[] = {0, 1, 2}, after[] = {9, 10, 11};
    static const GLubyte octets[] = {0, 1, 2};
    static const void *const lists[] = {words, after};
    static const GLsizei count[] = {3, 3};
    static const GLint base[] = {AT, AT - 9};
    static const struct line twice[] = {{10, 10, 90, 30, false},
                                        {90, 30, 20, 80, true},
                                        {10, 10, 90, 30, false},
                                        {90, 30, 20, 80, true}};
    static const struct line fifth[] = {{10, 10, 90, 30, false}, {20, 80, 10, 10, false}};
    const __typeof__(&glDrawElementsBaseVertex) based = GL(DrawElementsBaseVertex);
    for (unsigned i = 0; i < FAR * 4u; i++)
        colour[i / 4u][i % 4u] = (GLubyte)(i / 4u + i % 4u);
    for (unsigned i = 0; i < 3; i++)
        memcpy(v[AT + i], slant[i], sizeof(v[0]));
    memcpy(v[1], slant[1], sizeof(v[0]));
    memcpy(colour[1], colour[AT + 1], sizeof(colour[0]));
    memcpy(v[AT + 3], slant[0], sizeof(v[0]));
    memcpy(v[AT + 4], slant[1], sizeof(v[0]));
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(EnableClientState)(GL_COLOR_ARRAY);
    GL(VertexPointer)(2, GL_FLOAT, 0, v);
    GL(ColorPointer)(4, GL_UNSIGNED_BYTE, 0, colour);
    begin("vertices past 65535");
    GL(DrawArrays)(GL_LINE_STRIP, AT, 3);
    GL(Flush)();
    slanted(slants, 2);
    begin("32-bit indices, all past 65535");
    GL(DrawElements)(GL_LINE_STRIP, 3, GL_UNSIGNED_INT, near_ones);
    GL(Flush)();
    slanted(slants, 2);
    begin("32-bit indices on both sides of 65535");
    GL(DrawElements)(GL_LINE_STRIP, 3, GL_UNSIGNED_INT, both_ends);
    GL(Flush)();
    slanted(slants, 2);
    begin("a base vertex");
    based(GL_LINE_STRIP, 3, GL_UNSIGNED_SHORT, words, AT);
    GL(Flush)();
    slanted(slants, 2);
    begin("a base vertex under bytes");
    based(GL_LINE_STRIP, 3, GL_UNSIGNED_BYTE, octets, AT);
    GL(Flush)();
    slanted(slants, 2);
    begin("a base vertex below 0");
    GL(VertexPointer)(2, GL_FLOAT, 0, v + AT);
    GL(ColorPointer)(4, GL_UNSIGNED_BYTE, 0, colour + AT);
    based(GL_LINE_STRIP, 3, GL_UNSIGNED_SHORT, after, -9);
    GL(Flush)();
    slanted(slants, 2);
    begin("an application's range of indices that is not theirs");
    GL(DrawRangeElements)(GL_LINE_STRIP, 9, 10, 3, GL_UNSIGNED_SHORT, words);
    GL(Flush)();
    slanted(slants, 2);
    begin("a base vertex for each sub-draw");
    GL(VertexPointer)(2, GL_FLOAT, 0, v);
    GL(ColorPointer)(4, GL_UNSIGNED_BYTE, 0, colour);
    GL(MultiDrawElementsBaseVertex)(GL_LINE_STRIP, count, GL_UNSIGNED_SHORT, lists, 2, base);
    GL(Flush)();
    slanted(twice, 4);

    /* GL leaves out the vertices after the last whole line */
    GL(DisableClientState)(GL_COLOR_ARRAY);
    begin("an odd number of vertices");
    GL(DrawArrays)(GL_LINES, AT, 5);
    GL(Flush)();
    compare(fifth, 2);
    begin("a line without its end");
    GL(DrawArrays)(GL_LINES, AT, 1);
    GL(DrawArrays)(GL_LINE_STRIP, AT, 1);
    GL(DrawArrays)(GL_LINE_LOOP, AT, 1);
    GL(Flush)();
    CHECK(GL(GetError)() == GL_NO_ERROR && !skipped && !draws && !listed);
    GL(DisableClientState)(GL_VERTEX_ARRAY);
}

/* A draw that was left out for WHY, and nothing of it is left. */
static void left_out(const char *why)
{
    GL(Flush)();
    CHECK(GL(GetError)() == GL_NO_ERROR && calls == 1 && !draws && !listed && skipped == 1);
    CHECK(!strcmp(skip_reason, why) && !driver->vb[driver->vb_count].buffer.resource);
}
static void refusals(void)
{
    static const GLushort words[] = {0, 1, 2, 3};
    GLuint buffer[2];
    GL(GenBuffers)(2, buffer);
    GL(BindBuffer)(GL_ARRAY_BUFFER, buffer[0]);
    GL(BufferData)(GL_ARRAY_BUFFER, sizeof(slant), slant, GL_STATIC_DRAW);
    GL(BindBuffer)(GL_ELEMENT_ARRAY_BUFFER, buffer[1]);
    GL(BufferData)(GL_ELEMENT_ARRAY_BUFFER, sizeof(words), words, GL_STATIC_DRAW);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(VertexPointer)(2, GL_FLOAT, 0, NULL);
    begin("indices of a vertex past the buffer");
    GL(DrawElements)(GL_LINE_STRIP, 4, GL_UNSIGNED_SHORT, NULL);
    left_out("line stipple: vertices past their buffer");
    begin("a base vertex that leads before the buffer");
    GL(DrawElementsBaseVertex)(GL_LINE_STRIP, 3, GL_UNSIGNED_SHORT, NULL, -1);
    left_out("line stipple: vertices past their buffer");
    begin("vertices past the buffer without indices");
    GL(DrawArrays)(GL_LINES, 2, 2);
    left_out("line stipple: vertices past their buffer");
    begin("more indices than the buffer holds");
    GL(DrawElements)(GL_LINE_STRIP, 5, GL_UNSIGNED_SHORT, NULL);
    left_out("indices the GPU path does not take");
    begin("colours past the end of theirs");
    GL(EnableClientState)(GL_COLOR_ARRAY);
    GL(ColorPointer)(4, GL_UNSIGNED_BYTE, sizeof(slant) - 4u, NULL);
    GL(DrawElements)(GL_LINE_STRIP, 3, GL_UNSIGNED_SHORT, NULL);
    left_out("line stipple: vertices past their buffer");
    GL(DisableClientState)(GL_COLOR_ARRAY);
    begin("a list past 2 GB");
    rows_asked = 0;
    GL(DrawArrays)(GL_LINE_STRIP, 0, 54 << 20);
    left_out("line stipple: memory");
    CHECK(!rows_asked);
    begin("no buffer for the list");
    without = BUFFER;
    GL(DrawElements)(GL_LINE_STRIP, 3, GL_UNSIGNED_SHORT, NULL);
    left_out("line stipple: memory");
    begin("no memory for the list's indices");
    without = INDICES;
    GL(DrawElements)(GL_LINE_STRIP, 3, GL_UNSIGNED_SHORT, NULL);
    left_out("line stipple: memory");
    without = NOTHING;
    begin("the same line with memory");
    GL(DrawElements)(GL_LINE_STRIP, 3, GL_UNSIGNED_SHORT, NULL);
    GL(Flush)();
    compare(slants, 2);
    GL(DisableClientState)(GL_VERTEX_ARRAY);
    GL(BindBuffer)(GL_ARRAY_BUFFER, 0);
    GL(BindBuffer)(GL_ELEMENT_ARRAY_BUFFER, 0);
    GL(DeleteBuffers)(2, buffer);
}

static void attach(GLuint program, GLenum stage, const char *source)
{
    const GLuint shader = GL(CreateShader)(stage);
    GL(ShaderSource)(shader, 1, &source, NULL);
    GL(CompileShader)(shader);
    GL(AttachShader)(program, shader);
    GL(DeleteShader)(shader);
}
/* PIXELS: NULL for the fixed function's. */
static GLuint use_both(const char *source, const char *pixels)
{
    const GLuint program = GL(CreateProgram)();
    GLint linked = 0;
    attach(program, GL_VERTEX_SHADER, source);
    if (pixels)
        attach(program, GL_FRAGMENT_SHADER, pixels);
    GL(LinkProgram)(program);
    GL(GetProgramiv)(program, GL_LINK_STATUS, &linked);
    CHECK(linked);
    GL(UseProgram)(program);
    return program;
}
static GLuint use(const char *source)
{
    return use_both(source, NULL);
}
static void programs(void)
{
    begin("a flat colour that shares the position's input");
    use("void main() { gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;\n"
        "    gl_FrontColor = gl_Vertex; }\n");
    GL(ShadeModel)(GL_FLAT);
    vertices(GL_LINE_STRIP, slant, 3);
    GL(Flush)();
    compare(slants, 2);
    CHECK(row_bytes == 2 * 8 + 12 || row_bytes == 2 * 16 + 12);
    /* the flat cache's entry is the strip's, not the list's */
    GLuint buffer;
    unsigned strips = 0;
    GL(GenBuffers)(1, &buffer);
    GL(BindBuffer)(GL_ARRAY_BUFFER, buffer);
    GL(BufferData)(GL_ARRAY_BUFFER, sizeof(slant), slant, GL_STATIC_DRAW);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(VertexPointer)(2, GL_FLOAT, 0, NULL);
    for (unsigned again = 0; again < 3; again++) {
        begin("such a strip from a buffer");
        GL(DrawArrays)(GL_LINE_STRIP, 0, 3);
        GL(Flush)();
        compare(slants, 2);
    }
    for (unsigned i = 0; i < driver->flat->count; i++)
        if (driver->flat->entry[i].key.mode == MESA_PRIM_LINE_STRIP) {
            CHECK(!driver->flat->entry[i].scanned && !driver->flat->entry[i].rows);
            strips++;
        }
    CHECK(strips);
    GL(DisableClientState)(GL_VERTEX_ARRAY);
    GL(BindBuffer)(GL_ARRAY_BUFFER, 0);
    GL(DeleteBuffers)(1, &buffer);
    GL(ShadeModel)(GL_SMOOTH);

    begin("one changed program for all its draws");
    const GLuint kept =
        use("void main() { gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;\n"
            "    gl_FrontColor = gl_Color; }\n");
    vertices(GL_LINE_STRIP, slant, 3);
    GL(Flush)();
    const struct poulsback_vertex_shader *const changed = lined;
    vertices(GL_LINE_STRIP, slant, 3);
    GL(Flush)();
    CHECK(!skipped && draws == 2 && lined == changed);
    lined_freed = false;
    GL(UseProgram)(0);
    GL(DeleteProgram)(kept);
    begin("points after it");
    vertices(GL_POINTS, slant, 3);
    GL(Flush)();
    CHECK(lined == changed && lined_freed);

    begin("a fragment program with derivatives");
    static const char plain[] =
        "varying vec4 at;\n"
        "void main() { gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex; at = gl_Vertex; }\n";
    use_both(plain, "varying vec4 at; void main() { gl_FragColor = dFdx(at); }\n");
    vertices(GL_LINES, slant, 2);
    GL(Flush)();
    compare(slants, 1);
    CHECK(!skipped);
    begin("a fragment program that draws by its uniforms' values alone");
    const GLuint valued = use_both(plain, "uniform int value; varying vec4 at;\n"
                                          "void main() {\n"
                                          "    float sum = 0.0;\n"
                                          "    for (int i = 0; i < value; i++) {\n"
                                          "        if (at.x < float(i)) break;\n"
                                          "        sum += fwidth(at.y * float(i));\n"
                                          "    }\n"
                                          "    gl_FragColor = vec4(sum);\n"
                                          "}\n");
    GL(Uniform1i)(GL(GetUniformLocation)(valued, "value"), 4);
    vertices(GL_LINES, slant, 2);
    GL(Flush)();
    CHECK(driver->bound[FS]->u.fs.refused);
    CHECK(!draws && !calls && skipped == 1 && !strcmp(skip_reason, "derivatives"));
    GL(Disable)(GL_LINE_STIPPLE);
    begin("the same without a stipple");
    vertices(GL_LINES, slant, 2);
    GL(Flush)();
    CHECK(draws && !skipped);
    GL(Enable)(GL_LINE_STIPPLE);

    begin("a computed position");
    use("void main() { gl_Position = gl_ModelViewProjectionMatrix * (gl_Vertex * gl_Vertex);\n"
        "    gl_FrontColor = gl_Color; }\n");
    vertices(GL_LINES, slant, 2);
    GL(Flush)();
    CHECK(!draws && skipped == 1 && !strcmp(skip_reason, "line stipple: a computed position"));
    begin("sixteen outputs: the distances from six clip planes and all of GL's");
    use("void main() { gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;\n"
        "    gl_ClipVertex = gl_Vertex; gl_PointSize = gl_Vertex.x; gl_FogFragCoord = gl_Vertex.y;\n"
        "    gl_FrontColor = gl_BackColor = gl_Color;\n"
        "    gl_FrontSecondaryColor = gl_BackSecondaryColor = gl_Color;\n"
        "    gl_TexCoord[0] = gl_TexCoord[1] = gl_TexCoord[2] = gl_TexCoord[3] = gl_Color;\n"
        "    gl_TexCoord[4] = gl_TexCoord[5] = gl_TexCoord[6] = gl_TexCoord[7] = gl_Color; }\n");
    for (GLenum plane = GL_CLIP_PLANE0; plane <= GL_CLIP_PLANE5; plane++)
        GL(Enable)(plane);
    vertices(GL_LINES, slant, 2);
    GL(Flush)();
    CHECK(!draws && skipped == 1 && !calls);
    CHECK(!strcmp(skip_reason, "line stipple: no room for an input"));
    begin("the same program with two of the planes");
    for (GLenum plane = GL_CLIP_PLANE2; plane <= GL_CLIP_PLANE5; plane++)
        GL(Disable)(plane);
    vertices(GL_LINES, slant, 2);
    GL(Flush)();
    compare(slants, 1);
    GL(Disable)(GL_CLIP_PLANE0);
    GL(Disable)(GL_CLIP_PLANE1);
    begin("points and triangles beside stippled lines");
    vertices(GL_POINTS, slant, 2);
    vertices(GL_TRIANGLES, slant, 3);
    GL(Flush)();
    CHECK(draws && !skipped && !calls);
    GL(UseProgram)(0);
}

/* The texture has WANT's bits, the lowest first, twice in every row: 0 for a set one. */
static void texels(unsigned want)
{
    struct pipe_context *pipe = (struct pipe_context *)&driver->base;
    struct pipe_transfer *transfer;
    const uint8_t *texel = pipe_texture_map(pipe, driver->stipple.texture, 0, 0, PIPE_MAP_READ, 0,
                                            0, 32, 32, &transfer);
    CHECK(texel);
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++)
            CHECK(texel[y * transfer->stride + x] == (want >> x % 16 & 1 ? 0 : 255));
    pipe_texture_unmap(pipe, transfer);
}
/* The texture's rows for a line's pattern, and for a polygon's after it. */
static void textures(void)
{
    GLubyte stripes[128];
    memset(stripes, 0xf0, sizeof(stripes));
    GL(PolygonStipple)(stripes);
    begin("a line's pattern after a polygon's");
    GL(Enable)(GL_POLYGON_STIPPLE);
    vertices(GL_TRIANGLES, slant, 3);
    GL(LineStipple)(1, 0x1234);
    vertices(GL_LINES, slant, 2);
    GL(Flush)();
    CHECK(!skipped && draws == 2);
    CHECK(driver->stipple.current && driver->stipple.line == 0x11234u);
    texels(0x1234);
    begin("and back");
    vertices(GL_TRIANGLES, slant, 3);
    GL(Flush)();
    CHECK(!skipped && draws == 1 && driver->stipple.current && !driver->stipple.line);
    GL(Disable)(GL_POLYGON_STIPPLE);
    /* the frame keeps the first pattern's storage for the first line */
    begin("two patterns and two programs in one frame");
    GL(LineStipple)(1, 0x00ff);
    vertices(GL_LINES, slant, 2);
    GL(LineStipple)(1, 0x1234);
    CHECK(draws <= 1 && !skipped);
    use("void main() { gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;\n"
        "    gl_FrontColor = gl_Color; }\n");
    const unsigned before = draws;
    const uint32_t first = pattern_bo;
    vertices(GL_LINES, slant, 2);
    GL(LineStipple)(3, 0x1234);
    GL(UseProgram)(0);
    CHECK(before == 1 && draws == 2 && pattern_bo != first);
    const uint32_t second = pattern_bo;
    vertices(GL_LINES, slant, 2);
    GL(Flush)();
    CHECK(!skipped && draws == 3 && pattern_bo == second);
    texels(0x1234);
    stipple(1);
}

static struct pipe_resource *buffers[ST_ATTACHMENT_COUNT];
static unsigned window_width;
static bool validate(struct st_context *st, struct pipe_frontend_drawable *window,
                     const enum st_attachment_type *statts, unsigned count,
                     struct pipe_resource **out, struct pipe_resource **resolve)
{
    struct pipe_screen *screen = st->pipe->screen;
    const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                    .format = window->visual->color_format,
                                    .width0 = window_width,
                                    .height0 = SIZE + 5,
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET};
    (void)resolve;
    for (unsigned i = 0; i < count; i++) {
        if (!buffers[statts[i]])
            buffers[statts[i]] = screen->resource_create(screen, &t);
        CHECK(buffers[statts[i]]);
        pipe_resource_reference(&out[i], buffers[statts[i]]);
    }
    return true;
}
static bool flush_front(struct st_context *st, struct pipe_frontend_drawable *window,
                        enum st_attachment_type statt)
{
    return st && window && statt == ST_ATTACHMENT_BACK_LEFT;
}
static void setup(void)
{
    GL(MatrixMode)(GL_PROJECTION);
    GL(LoadIdentity)();
    GL(Ortho)(0, SIZE, 0, SIZE, -1, 1);
    GL(Clear)(GL_COLOR_BUFFER_BIT);
    GL(Enable)(GL_LINE_STIPPLE);
    stipple(1);
}
static void in_window(struct pipe_frontend_screen *frontend, unsigned width, GLint x)
{
    const struct st_visual visual = {.buffer_mask = ST_ATTACHMENT_BACK_LEFT_MASK,
                                     .color_format = PIPE_FORMAT_B8G8R8A8_UNORM};
    struct pipe_frontend_drawable window = {.stamp = 1,
                                            .ID = width,
                                            .fscreen = frontend,
                                            .visual = &visual,
                                            .flush_front = flush_front,
                                            .validate = validate};
    struct st_context *st = gl_context_current(frontend, API_OPENGL_COMPAT, NULL);
    title = "a window";
    window_width = width;
    driver = (const struct poulsback_context *)st->pipe;
    CHECK(st_api_make_current(st, &window, &window));
    setup();
    stipple(3); /* a stage begins at a multiple of 16 pixels, not of 48 */
    GL(Viewport)(x, 3, SIZE, SIZE);
    struct line want[2];
    for (unsigned i = 0; i < 2; i++)
        want[i] = (struct line){slants[i].x0 + x, slants[i].y0 + 3, slants[i].x1 + x,
                                slants[i].y1 + 3, slants[i].on};
    flipped = false;
    begin(width > 2048 ? "a wide window" : "a window");
    vertices(GL_LINE_STRIP, slant, 3);
    GL(Flush)();
    CHECK(driver->wide.active == (width > 2048));
    compare(want, 2);
    stipple(1);
    if (!driver->wide.active)
        ties((float)x, 3);
    places((float)x, 3);
    flipped = true;
    st_api_make_current(st, NULL, NULL);
    st_destroy_context(st);
    st_api_destroy_drawable(&window);
    for (unsigned i = 0; i < ST_ATTACHMENT_COUNT; i++)
        pipe_resource_reference(&buffers[i], NULL);
}

int main(void)
{
    struct pipe_frontend_screen frontend = {0};
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    frontend.screen = screen;
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    gl_target(SIZE);
    driver = (const struct poulsback_context *)st->pipe;
    setup();
    shapes();
    ties(0, 0);
    places(0, 0);
    cuts();
    arrays();
    indices();
    refusals();
    programs();
    textures();
    begin("a viewport past the vertex range");
    GL(Viewport)(-1000, 0, 2048, SIZE);
    GL(LoadIdentity)();
    GL(Ortho)(-1000, 1048, 0, SIZE, -1, 1);
    vertices(GL_LINE_STRIP, slant, 3);
    GL(Flush)();
    CHECK(driver->viewport_past);
    compare(slants, 2);
    st_destroy_context(st);
    in_window(&frontend, SIZE, 0);
    in_window(&frontend, WIDE, 2100);
    st_screen_destroy(&frontend);
    screen->destroy(screen);
    title = "the end";
    CHECK(!captable_held());
    puts("poulsback-line-stipple: ok");
    return 0;
}

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The rows of flat draws that the clipper may cut, whose colours are computed from the position
 * (docs/internals/mesa/draw-state.md#constants-flat-shading-and-ownership), through a real GL
 * context of the locked Mesa on the product's screen, over the capability table's kernel
 * (test_captable_kernel.c), which runs no job.
 *
 * The rows that such a draw uploads: every corner's own position, then the provoking corner's
 * normal, then its position for the colours' part of the program. Under fixed function with a light
 * at a position, and for a GLSL program whose colour branches on the position; for triangles, lines
 * and outlines, by themselves and between draws that need no such rows. A draw that the clipper
 * leaves whole and a smooth one upload none, the first but for a viewport that reaches past the
 * pixels at which the hardware holds a vertex: the clipper cuts there too.
 *
 * usage: poulsback-flat-colours */
#include "test_captable.h"
#include "poulsback_context_private.h"
#include "poulsback_metrics.h"
#include "poulsback_public.h"
#include "poulsback_vertex.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "util/u_upload_mgr.h"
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

/* the driver's own uploads of rows since the last case: how many, and the last one */
static struct {
    unsigned count, bytes;
    const float *row;
} upload;
void __real_u_upload_alloc_ref(struct u_upload_mgr *, unsigned, unsigned, unsigned, unsigned *,
                               struct pipe_resource **, void **);
void __wrap_u_upload_alloc_ref(struct u_upload_mgr *, unsigned, unsigned, unsigned, unsigned *,
                               struct pipe_resource **, void **);
void __wrap_u_upload_alloc_ref(struct u_upload_mgr *u, unsigned low, unsigned size, unsigned align,
                               unsigned *offset, struct pipe_resource **out, void **map)
{
    __real_u_upload_alloc_ref(u, low, size, align, offset, out, map);
    upload.count++, upload.bytes = size, upload.row = *map;
}
static unsigned skipped, draws, indices[8]; /* of each draw since the last case */
/* the calls of gpu_draw and the sub-draws, which each ask once, and the shapes that were tested for
 * a cut */
static unsigned calls, tested;
static bool splits = true; /* a split program is made */
uint32_t __real_poulsback_vertex_shader_samplers(const struct poulsback_vertex_shader *);
uint32_t __wrap_poulsback_vertex_shader_samplers(const struct poulsback_vertex_shader *);
uint32_t __wrap_poulsback_vertex_shader_samplers(const struct poulsback_vertex_shader *vs)
{
    calls++;
    return __real_poulsback_vertex_shader_samplers(vs);
}
bool __real_poulsback_vertex_draw_cut(struct poulsback_context *, const struct pipe_draw_info *,
                                      const struct pipe_draw_start_count_bias *, uint32_t,
                                      struct poulsback_flat_entry **);
bool __wrap_poulsback_vertex_draw_cut(struct poulsback_context *, const struct pipe_draw_info *,
                                      const struct pipe_draw_start_count_bias *, uint32_t,
                                      struct poulsback_flat_entry **);
bool __wrap_poulsback_vertex_draw_cut(struct poulsback_context *c,
                                      const struct pipe_draw_info *info,
                                      const struct pipe_draw_start_count_bias *d, uint32_t shared,
                                      struct poulsback_flat_entry **entry)
{
    tested++;
    return __real_poulsback_vertex_draw_cut(c, info, d, shared, entry);
}
struct poulsback_vertex_shader *
__real_poulsback_vertex_shader_create_split(const struct nir_shader *,
                                            const struct poulsback_vertex_shader *);
struct poulsback_vertex_shader *
__wrap_poulsback_vertex_shader_create_split(const struct nir_shader *,
                                            const struct poulsback_vertex_shader *);
struct poulsback_vertex_shader *
__wrap_poulsback_vertex_shader_create_split(const struct nir_shader *nir,
                                            const struct poulsback_vertex_shader *vs)
{
    return splits ? __real_poulsback_vertex_shader_create_split(nir, vs) : NULL;
}
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    fprintf(stderr, "skipped: %s\n", why);
    skipped++;
    __real_poulsback_metrics_skipped(what, why);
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
    if (draws < ARRAY_SIZE(indices))
        indices[draws] = g->count;
    draws++;
    return __real_poulsback_ws_render_draw_gpu(r, shape, g);
}

enum { SIZE = 64, INSIDE = 0, CUT = 3, OTHER = 6, VERTICES = 9 };
/* a triangle inside the view volume, one that the left plane cuts, and another inside */
static const float vertex[VERTICES][6] = {
    {0, 0, 0, 0, 0, 1},     {0.5f, 0, 0, 0, 1, 0}, {0, 0.5f, 0, 1, 0, 0},
    {-3, 0, 0, 0, 0, 1},    {0.5f, 0, 0, 0, 1, 0}, {0, 0.5f, 0, 1, 0, 0},
    {0, 0.25f, 0, 0, 0, 1}, {0.5f, 0, 0, 0, 1, 0}, {0, 0.5f, 0, 1, 0, 0}};

/* The last upload is the PRIMITIVES of PER corners from vertex FIRST on, gathered. */
static void rows(unsigned first, unsigned primitives, unsigned per)
{
    CHECK(upload.bytes == primitives * per * 48u);
    for (unsigned t = 0; t < primitives; t++)
        for (unsigned k = 0; k < per; k++) {
            const float *row = upload.row + 12u * (t * per + k);
            const float *own = vertex[first + t * per + k],
                        *last = vertex[first + (t + 1) * per - 1];
            CHECK(!memcmp(row, own, 12) && !memcmp(row + 4, last + 3, 12) &&
                  !memcmp(row + 8, last, 12));
        }
}
static void drawn(unsigned uploads, unsigned gpu_draws)
{
    GL(Flush)();
    CHECK(GL(GetError)() == GL_NO_ERROR && !skipped);
    if (upload.count != uploads || draws != gpu_draws)
        fprintf(stderr, "%s: %u uploads and %u draws, want %u and %u\n", title, upload.count, draws,
                uploads, gpu_draws);
    CHECK(upload.count == uploads && draws == gpu_draws);
    upload.count = draws = 0;
}

static const struct poulsback_context *driver;
static void cases(void)
{
    static const GLint first[] = {INSIDE, OTHER, CUT, INSIDE, OTHER};
    static const GLsizei count[] = {3, 3, 3, 3, 3};
    /* written anew: no rows are kept */
    GL(BufferData)(GL_ARRAY_BUFFER, sizeof(vertex), vertex, GL_STATIC_DRAW);
    title = "inside the view volume";
    GL(DrawArrays)(GL_TRIANGLES, INSIDE, 3);
    drawn(0, 1);
    title = "cut";
    GL(DrawArrays)(GL_TRIANGLES, CUT, 3);
    drawn(1, 1);
    rows(CUT, 1, 3);
    title = "between others";
    calls = 0;
    GL(MultiDrawArrays)(GL_TRIANGLES, first, count, 5);
    /* the cut one alone, the two before and the two behind it a run each, though the rows of a run
     * lie apart; the shape's rows are kept from its second draw on */
    drawn(0, 3);
    CHECK(calls == 3 + 3);           /* those before it, itself, those behind it */
    CHECK(driver->flat->count == 3); /* one entry a shape */
    title = "joined calls of other modes";
    calls = 0;
    GL(DrawArrays)(GL_TRIANGLES, INSIDE, 3);
    GL(DrawArrays)(GL_TRIANGLES, CUT, 3);
    GL(DrawArrays)(GL_TRIANGLE_STRIP, OTHER - 2, 5);
    GL(DrawArrays)(GL_TRIANGLES, OTHER, 3);
    GL(Flush)();
    CHECK(GL(GetError)() == GL_NO_ERROR && !skipped && draws == 3);
    CHECK(indices[0] == 3 && indices[1] == 3); /* the first, the cut one */
    CHECK(indices[2] == 9 + 3);                /* the strip's three triangles and the last */
    upload.count = draws = 0;
    title = "inside the view volume, past the vertex range";
    GL(BufferData)(GL_ARRAY_BUFFER, sizeof(vertex), vertex, GL_STATIC_DRAW);
    GL(Viewport)(-600, 0, 2048, SIZE);
    GL(DrawArrays)(GL_TRIANGLES, OTHER, 3);
    drawn(1, 1);
    rows(OTHER, 1, 3);
    GL(Viewport)(0, 0, SIZE, SIZE);
    title = "lines";
    GL(DrawArrays)(GL_LINES, INSIDE, 4);
    drawn(1, 1);
    rows(INSIDE, 2, 2);
    title = "outlines";
    GL(PolygonMode)(GL_FRONT_AND_BACK, GL_LINE);
    GL(DrawArrays)(GL_TRIANGLES, INSIDE, 3);
    drawn(0, 1);
    GL(DrawArrays)(GL_TRIANGLES, CUT, 6);
    drawn(1, 1);
    rows(CUT, 2, 3);
    GL(PolygonMode)(GL_FRONT_AND_BACK, GL_FILL);
    title = "points";
    GL(DrawArrays)(GL_POINTS, CUT, 3);
    drawn(0, 1);
    title = "smooth";
    GL(ShadeModel)(GL_SMOOTH);
    GL(DrawArrays)(GL_TRIANGLES, CUT, 3);
    drawn(0, 1);
    GL(ShadeModel)(GL_FLAT);
}

static void use(const char *source)
{
    const GLuint shader = GL(CreateShader)(GL_VERTEX_SHADER), program = GL(CreateProgram)();
    GLint linked = 0;
    GL(ShaderSource)(shader, 1, &source, NULL);
    GL(CompileShader)(shader);
    GL(AttachShader)(program, shader);
    GL(LinkProgram)(program);
    GL(GetProgramiv)(program, GL_LINK_STATUS, &linked);
    CHECK(linked);
    GL(UseProgram)(program);
}
/* a colour array and a current normal, which the colour shares with another output */
static void unshared(void)
{
    title = "a colour of its own beside a shared current normal";
    use("void main() {\n"
        "    gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;\n"
        "    gl_FrontColor = gl_Color * gl_Normal.z;\n"
        "    gl_TexCoord[0] = gl_Vertex + gl_Normal.xyzz;\n"
        "}\n");
    GL(BufferData)(GL_ARRAY_BUFFER, sizeof(vertex), vertex, GL_STATIC_DRAW);
    GL(DisableClientState)(GL_NORMAL_ARRAY);
    GL(EnableClientState)(GL_COLOR_ARRAY);
    GL(ColorPointer)(3, GL_FLOAT, 24, (const void *)12);
    tested = 0;
    GL(DrawArrays)(GL_TRIANGLES, CUT, 3);
    drawn(1, 1);
    CHECK(!tested && upload.bytes >= 3u * 32u);
    const unsigned row = upload.bytes / 12u;
    unsigned provoking = 0;
    for (unsigned at = 0; at + 3u <= row; at++)
        provoking += !memcmp(upload.row + at, vertex[CUT + 2] + 3, 12) &&
                     !memcmp(upload.row + row + at, vertex[CUT + 2] + 3, 12);
    CHECK(provoking);
    GL(DisableClientState)(GL_COLOR_ARRAY);
    GL(EnableClientState)(GL_NORMAL_ARRAY);
}
/* two programs of the same inputs that share the position, each with another array for its colours
 * alone: neither takes the rows kept for the other */
static void another(void)
{
    static const char *const source[] = {
        "void main() {\n"
        "    gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;\n"
        "    gl_FrontColor = gl_Vertex.x > 0.1 ? gl_Normal.xyzz : gl_Normal.zxyy;\n"
        "    gl_TexCoord[0] = gl_Color;\n"
        "}\n",
        "void main() {\n"
        "    gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;\n"
        "    gl_FrontColor = gl_Vertex.x > 0.1 ? gl_Color.xyzz : gl_Color.zxyy;\n"
        "    gl_TexCoord[0] = gl_Normal.xyzz;\n"
        "}\n"};
    title = "another program's colours";
    GL(BufferData)(GL_ARRAY_BUFFER, sizeof(vertex), vertex, GL_STATIC_DRAW);
    GL(EnableClientState)(GL_COLOR_ARRAY);
    GL(ColorPointer)(3, GL_FLOAT, 24, NULL);
    for (unsigned s = 0; s < 2; s++) {
        use(source[s]);
        GL(DrawArrays)(GL_TRIANGLES, CUT, 3);
        drawn(1, 1);
        CHECK(upload.bytes == 3u * 64u);
        for (unsigned k = 0; k < 3; k++) {
            const float *row = upload.row + 16u * k, *own = vertex[CUT + k],
                        *last = vertex[CUT + 2];
            CHECK(!memcmp(row, own, 12) && !memcmp(row + 4, (s ? own : last) + 3, 12) &&
                  !memcmp(row + 8, s ? last : own, 12) && !memcmp(row + 12, last, 12));
        }
        for (unsigned k = 0; k < 2; k++) { /* kept, then taken */
            GL(DrawArrays)(GL_TRIANGLES, CUT, 3);
            drawn(0, 1);
        }
    }
    CHECK(driver->flat->count == 2);
    GL(DisableClientState)(GL_COLOR_ARRAY);
}
/* a program whose split form is refused draws, and later shapes are not tested */
static void refused(const char *source)
{
    title = "no split program";
    splits = false;
    use(source);
    GL(DrawArrays)(GL_TRIANGLES, CUT, 3);
    drawn(1, 1); /* the normal's rows: only the shared position mixes */
    tested = 0;
    GL(DrawArrays)(GL_TRIANGLES, CUT, 3);
    drawn(0, 1);
    CHECK(!tested);
    splits = true;
}
int main(void)
{
    static const char *const source =
        "void main() {\n"
        "    gl_Position = gl_ModelViewProjectionMatrix * gl_Vertex;\n"
        "    if (gl_Vertex.x > 0.1) gl_FrontColor = gl_Vertex + gl_Normal.xyzz;\n"
        "    else gl_FrontColor = gl_Normal.zxyy;\n"
        "}\n";
    static const float light[4] = {1, 2, 3, 1};
    struct pipe_frontend_screen frontend = {0};
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    frontend.screen = screen;
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    GLuint buffer;
    gl_target(SIZE);
    GL(Clear)(GL_COLOR_BUFFER_BIT);
    GL(ShadeModel)(GL_FLAT);
    GL(GenBuffers)(1, &buffer);
    GL(BindBuffer)(GL_ARRAY_BUFFER, buffer);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(VertexPointer)(3, GL_FLOAT, 24, NULL);
    GL(EnableClientState)(GL_NORMAL_ARRAY);
    GL(NormalPointer)(GL_FLOAT, 24, (const void *)12);
    GL(Enable)(GL_LIGHTING);
    GL(Enable)(GL_LIGHT0);
    GL(Lightfv)(GL_LIGHT0, GL_POSITION, light);
    driver = (const struct poulsback_context *)st->pipe;
    cases();
    use(source);
    cases();
    refused(source);
    unshared();
    another();
    st_destroy_context(st);
    st_screen_destroy(&frontend);
    screen->destroy(screen);
    title = "the end";
    CHECK(!captable_held());
    puts("poulsback-flat-colours: ok");
    return 0;
}

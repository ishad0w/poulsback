// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* When a program gets a variant for a new uniform value or a new grouping of its texture reads,
 * through a real GL context of the locked Mesa on the product's screen, over the capability
 * table's kernel (test_captable_kernel.c), which runs no job: the variants made, the draws left to
 * the program and the skipped ones are counted.
 *
 * A frame has its number (poulsback_ws_render_frame_sequence) only from its first GPU draw on, and
 * the choice of the variant comes before that. So each case draws as the first draw of its frame,
 * right after a clear, and after another program's draw, and all must end alike. The programs: a
 * loop whose bound is the uniform, which the loop budget would cut in the program's own draw; a
 * read that the backend takes only without the per-pixel loop beside it; a read in a condition; a
 * select. A program's first value has its variant at first sight. A later one has it then for all
 * but the select, whose later values have theirs in their second frame. Then what the budget
 * allows over many frames, programs that are refused at their creation and draw by variants alone,
 * what counts as one frame, and programs that leave a draw's textures or its epilogue too few
 * constant words.
 *
 * usage: poulsback-uniform-variants */
#include "test_captable.h"
#include "poulsback_context_private.h"
#include "poulsback_metrics.h"
#include "poulsback_public.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static const char *title = "setup";
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: %s: CHECK failed: %s\n", __FILE__, __LINE__, title, #x);       \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
#include "test_gl_context.h"

/* since the last count_reset */
static struct {
    unsigned folds, twins, generic, skipped, cut;
    unsigned refused; /* programs, for good */
    unsigned made;    /* programs and variants tried */
    unsigned roomy;   /* programs tried with more room for constants */
    unsigned links;   /* of a vertex program */
    unsigned discard; /* draws in the pass of a discard */
    const char *skip; /* why the last skipped draw was */
} count;
void __real_poulsback_metrics_compiled(enum poulsback_metrics_compile);
void __wrap_poulsback_metrics_compiled(enum poulsback_metrics_compile);
void __wrap_poulsback_metrics_compiled(enum poulsback_metrics_compile what)
{
    count.folds += what == POULSBACK_METRICS_FS_FOLD;
    count.links += what == POULSBACK_METRICS_VS_LINK;
    __real_poulsback_metrics_compiled(what);
}
void __real_poulsback_metrics_fold_generic(void);
void __wrap_poulsback_metrics_fold_generic(void);
void __wrap_poulsback_metrics_fold_generic(void)
{
    count.generic++;
    __real_poulsback_metrics_fold_generic();
}
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    if (what == POULSBACK_METRICS_PROGRAM)
        count.refused++;
    else {
        count.skipped++;
        count.skip = why;
    }
    __real_poulsback_metrics_skipped(what, why);
}
/* a draw whose loop the budget cuts */
void __real_poulsback_metrics_loop_truncated(const char *);
void __wrap_poulsback_metrics_loop_truncated(const char *);
void __wrap_poulsback_metrics_loop_truncated(const char *name)
{
    count.cut++;
    __real_poulsback_metrics_loop_truncated(name);
}
/* the next program or variant is refused as it is made */
static const char *refuse;
struct poulsback_fragment *__real_poulsback_fragment_create(enum sgx_use_core core,
                                                            const nir_shader *, const char **);
static struct poulsback_context *context;
/* the first program made since this was NULL */
static const struct poulsback_fragment *first_made;
struct poulsback_fragment *__wrap_poulsback_fragment_create(enum sgx_use_core core,
                                                            const nir_shader *, const char **);
struct poulsback_fragment *__wrap_poulsback_fragment_create(enum sgx_use_core core,
                                                            const nir_shader *nir, const char **why)
{
    count.made++;
    if (!refuse) {
        struct poulsback_fragment *f = __real_poulsback_fragment_create(core, nir, why);
        first_made = first_made ? first_made : f;
        return f;
    }
    *why = refuse;
    refuse = NULL;
    return NULL;
}
/* so many of the next programs with more room fail for want of memory */
static unsigned roomy_failures;
/* the words that the last of them left free */
static uint32_t roomy_reserved;
/* the programs with more room, while they live, and which of them are variants for a uniform's value */
static const struct poulsback_fragment *roomy_alive[8];
static bool roomy_variant[8];
void __real_poulsback_fragment_destroy(struct poulsback_fragment *);
void __wrap_poulsback_fragment_destroy(struct poulsback_fragment *);
void __wrap_poulsback_fragment_destroy(struct poulsback_fragment *f)
{
    for (unsigned k = 0; k < ARRAY_SIZE(roomy_alive); k++)
        if (roomy_alive[k] == f)
            roomy_alive[k] = NULL;
    __real_poulsback_fragment_destroy(f);
}
struct poulsback_fragment *__real_poulsback_fragment_create_reserved(enum sgx_use_core core,
                                                                     const nir_shader *, uint32_t,
                                                                     const char **);
struct poulsback_fragment *__wrap_poulsback_fragment_create_reserved(enum sgx_use_core core,
                                                                     const nir_shader *, uint32_t,
                                                                     const char **);
struct poulsback_fragment *__wrap_poulsback_fragment_create_reserved(enum sgx_use_core core,
                                                                     const nir_shader *nir,
                                                                     uint32_t reserved,
                                                                     const char **why)
{
    if (roomy_failures) {
        roomy_failures--;
        *why = "memory";
        return NULL;
    }
    struct poulsback_fragment *f =
        __real_poulsback_fragment_create_reserved(core, nir, reserved, why);
    CHECK(count.roomy < ARRAY_SIZE(roomy_alive));
    roomy_variant[count.roomy] = nir != context->bound[FS]->u.fs.nir;
    roomy_alive[count.roomy++] = f;
    roomy_reserved = reserved;
    return f;
}
/* Why a program is refused at its draws: FIRST_MADE at those that write stencil under a scissor, one
 * with more room at each, a variant with more room at each. */
static const char *first_refusal, *roomy_refusal, *variant_refusal;
static bool first_always; /* and FIRST_MADE at the others too */
/* The bound program with more room counts as one that keeps an if round its loops: it links no draw
 * that writes stencil under a scissor. */
static bool roomy_guarded;
/* so do the bound program's variants without a texture projector */
static bool unprojected_guarded;
static bool unprojected(const struct poulsback_fragment *f)
{
    const struct state *fs = context ? context->bound[FS] : NULL;
    for (unsigned k = 0; fs && f && k < ARRAY_SIZE(fs->u.fs.unproj); k++)
        if (f == fs->u.fs.unproj[k].fragment)
            return true;
    return false;
}
bool __real_poulsback_fragment_guarded(const struct poulsback_fragment *);
bool __wrap_poulsback_fragment_guarded(const struct poulsback_fragment *);
bool __wrap_poulsback_fragment_guarded(const struct poulsback_fragment *f)
{
    for (unsigned k = 0; roomy_guarded && k < ARRAY_SIZE(roomy_alive); k++)
        if (f && f == roomy_alive[k])
            return true;
    return (unprojected_guarded && unprojected(f)) || __real_poulsback_fragment_guarded(f);
}
/* the programs that draws asked, and the draws that write stencil so without the workaround */
static unsigned asked, plain_stencil;
static const char *refused_alpha; /* why a draw under an alpha test is refused, or NULL */
const struct poulsback_frame_fragment *
__real_poulsback_fragment_draw(struct poulsback_fragment *, const struct poulsback_fragment_state *,
                               const char **);
const struct poulsback_frame_fragment *
__wrap_poulsback_fragment_draw(struct poulsback_fragment *, const struct poulsback_fragment_state *,
                               const char **);
const struct poulsback_frame_fragment *
__wrap_poulsback_fragment_draw(struct poulsback_fragment *f,
                               const struct poulsback_fragment_state *s, const char **why)
{
    /* The target's colour load is independent of the application's program trials. */
    if (!context || f != context->load_fragment)
        asked++;
    *why = f == first_made && (first_always || s->key.stencil_pt) ? first_refusal : NULL;
    for (unsigned k = 0; k < ARRAY_SIZE(roomy_alive); k++)
        if (f == roomy_alive[k])
            *why = roomy_variant[k]                     ? variant_refusal
                   : roomy_guarded && s->key.stencil_pt ? "a guard round the loops"
                                                        : roomy_refusal;
    if (unprojected_guarded && unprojected(f) && (s->key.alpha_test || s->key.stencil_pt))
        *why = "a guard round the loops";
    if (refused_alpha && s->key.alpha_test)
        *why = refused_alpha;
    const struct poulsback_frame_fragment *drawn =
        *why ? NULL : __real_poulsback_fragment_draw(f, s, why);
    plain_stencil += drawn && s->key.stencil_pt && !drawn->phase2;
    count.discard += drawn && (drawn->isp[0] >> 25 & 7u) == 4u;
    return drawn;
}
struct poulsback_fragment *
__real_poulsback_fragment_create_twins(const struct poulsback_fragment *,
                                       const uint8_t[SGX535_FS_MAX_SAMPLERS]);
struct poulsback_fragment *
__wrap_poulsback_fragment_create_twins(const struct poulsback_fragment *,
                                       const uint8_t[SGX535_FS_MAX_SAMPLERS]);
struct poulsback_fragment *
__wrap_poulsback_fragment_create_twins(const struct poulsback_fragment *f,
                                       const uint8_t group[SGX535_FS_MAX_SAMPLERS])
{
    count.twins++;
    return __real_poulsback_fragment_create_twins(f, group);
}

static const char vertex[] = "#version 120\n"
                             "varying vec4 at;\n"
                             "void main() { gl_Position = gl_Vertex; at = gl_MultiTexCoord0; }\n";
static const char plain[] = "#version 120\n"
                            "varying vec4 at;\n"
                            "void main() { gl_FragColor = at; }\n";
/* The reads make its rounds dear: 20 of them over the target pass SGX535_LOOP_JOBS jobs. */
static const char loop[] =
    "#version 120\n"
    "uniform int value; uniform sampler2D still; varying vec4 at;\n"
    "void main() {\n"
    "    vec4 c = at;\n"
    "    for (int i = 0; i < value; i++)\n"
    "        c = texture2D(still, texture2D(still, texture2D(still, c.xy).yz).zw);\n"
    "    gl_FragColor = c;\n"
    "}\n";
static const char read_if[] = "#version 120\n"
                              "uniform bool value; uniform sampler2D image; varying vec4 at;\n"
                              "void main() {\n"
                              "    vec4 c = at;\n"
                              "    if (value) {\n"
                              "        c = texture2D(image, at.xy);\n"
                              "        for (int i = 0; i < 2; i++) c = c * at + vec4(0.2);\n"
                              "    }\n"
                              "    gl_FragColor = c;\n"
                              "}\n";
/* the same with a new variant for each value */
static const char read_unless[] = "#version 120\n"
                                  "uniform int value; uniform sampler2D image; varying vec4 at;\n"
                                  "void main() {\n"
                                  "    vec4 c = at;\n"
                                  "    if (value != 3) {\n"
                                  "        c = texture2D(image, at.xy);\n"
                                  "        for (int i = 0; i < 2; i++) c = c * at + vec4(0.2);\n"
                                  "    }\n"
                                  "    gl_FragColor = c;\n"
                                  "}\n";
/* its bound comes from a texture's texel: the driver cannot tell whether the budget cuts it */
static const char unknown[] =
    "#version 120\n"
    "uniform int value; uniform sampler2D image; varying vec4 at;\n"
    "void main() {\n"
    "    vec4 c = at;\n"
    "    float end = texture2D(image, vec2(0.5)).x * 8.0;\n"
    "    for (float i = 0.0; i < end; i += 1.0) c = fract(c.wxyz * at + vec4(0.3));\n"
    "    gl_FragColor = value == 3 ? c : c.wzyx * 0.5;\n"
    "}\n";
/* A read beside a loop that pixels leave by themselves, which only a variant knows the rounds of. */
#define BESIDE                                                                                     \
    "    for (int i = 0; i < (value == 3 ? 2 : 4); i++) {\n"                                       \
    "        if (c.x < 0.3) break;\n"                                                              \
    "        c = c * at + vec4(0.2);\n"                                                            \
    "    }\n"
static const char read_beside[] =
    "#version 120\n"
    "uniform int value; uniform sampler2D image; varying vec4 at;\n"
    "void main() {\n"
    "    vec4 c = at;\n" BESIDE "    gl_FragColor = c + texture2D(image, at.xy);\n"
    "}\n";
static const char chosen[] = "#version 120\n"
                             "uniform int value; varying vec4 at;\n"
                             "void main() { gl_FragColor = value == 3 ? at : at.wzyx * 0.5; }\n";
/* the same behind more ints than the constant registers hold: the value is read from the draw's copy */
static const char chosen_copy[] =
    "#version 120\n"
    "uniform ivec4 set[32]; uniform int value; varying vec4 at;\n"
    "void main() {\n"
    "    vec4 c = at;\n"
    "    for (int k = 0; k < 32; k++) c = c * 0.5 + vec4(set[k]) * at.wzyx;\n"
    "    gl_FragColor = value == 3 ? at : c;\n"
    "}\n";
/* A loop to half of the value, behind 128 ints and 128 literals: these leave no register to a
 * loop's bound either, so the value under the cut comes from the draw's copy. */
static const char *bound_copy(void)
{
    static char text[8192];
    int n = snprintf(text, sizeof(text),
                     "#version 120\n"
                     "uniform ivec4 set[32]; uniform int value; varying vec4 at;\n"
                     "void main() {\n"
                     "    vec4 c = at;\n");
    for (unsigned k = 0; k < 32; k++)
        n += snprintf(text + n, sizeof(text) - (size_t)n,
                      "    c = c * vec4(0.%u1, 0.%u1, 0.%u1, 0.%u1) + vec4(set[%u]) * at.wzyx;\n",
                      100u + 4u * k, 101u + 4u * k, 102u + 4u * k, 103u + 4u * k, k);
    snprintf(text + n, sizeof(text) - (size_t)n,
             "    for (int i = 0; i < value / 2; i++) c = fract(c.wxyz * at + vec4(0.3));\n"
             "    gl_FragColor = c;\n"
             "}\n");
    return text;
}
/* three reads at one coordinate */
static const char reads[] =
    "#version 120\n"
    "uniform sampler2D one, two, three; varying vec4 at;\n"
    "void main() {\n"
    "    gl_FragColor = texture2D(one, at.xy) + texture2D(two, at.xy) * texture2D(three, at.xy);\n"
    "}\n";
/* as read_beside, and two reads of other images at a scaled coordinate */
static const char reads_beside[] =
    "#version 120\n"
    "uniform int value; uniform sampler2D image, two, three; uniform vec2 scale;\n"
    "varying vec4 at;\n"
    "void main() {\n"
    "    vec4 c = texture2D(two, at.xy * scale) + texture2D(three, at.xy * scale);\n" BESIDE
    "    gl_FragColor = c + texture2D(image, at.xy);\n"
    "}\n";

/* Refused as they are created, as their values are not known then: a derivative in a loop that each
 * pixel leaves by itself, which must unroll; a search of an array by pixel, behind a per-pixel
 * condition, with a derivative beside it (SLOPED); and one that no value saves. The first two stay
 * loops for MANY_ROUNDS. Without the derivative the search draws as a loop, too. */
enum { MANY_ROUNDS = 100000 };
#define SLOPES(rounds)                                                                             \
    "void main() {\n"                                                                              \
    "    float c = 0.0;\n"                                                                         \
    "    for (int i = 0; i < " rounds "; i++) {\n"                                                 \
    "        float t = at.x * float(i + 1) - 0.5;\n"                                               \
    "        if (t > at.y + 8.0) break;\n"                                                         \
    "        c += smoothstep(-fwidth(t), fwidth(t), t);\n"                                         \
    "    }\n"                                                                                      \
    "    gl_FragColor = vec4(c);\n"                                                                \
    "}\n"
static const char slopes[] = "#version 120\n"
                             "uniform int value; varying vec4 at;\n" SLOPES("value");
/* The same with the rounds a floor, a ceil or a cut that the value alone decides, and at last with a
 * float for the counter. */
#define ROUNDED(rounds)                                                                            \
    {"a derivative in a loop to " rounds, "#version 120\n"                                         \
                                          "uniform int value; varying vec4 at;\n" SLOPES(rounds)}
static const struct {
    const char *title, *text;
} rounded_slopes[] = {ROUNDED("value / 2"),
                      ROUNDED("int(float(value) * 0.5)"),
                      ROUNDED("int(floor(float(value) * 0.5))"),
                      ROUNDED("int(ceil(float(value) * 0.5))"),
                      ROUNDED("int(floor(float(value) * 0.5 + 0.5))"),
                      ROUNDED("int(max(float(value), 0.0) * 0.5)"),
                      {"a derivative in a loop of a float to floor(float(value) * 0.5)",
                       "#version 120\n"
                       "uniform int value; varying vec4 at;\n"
                       "void main() {\n"
                       "    float c = 0.0;\n"
                       "    for (float i = 0.0; i < floor(float(value) * 0.5); i += 1.0) {\n"
                       "        float t = at.x * i - 0.5;\n"
                       "        if (t > at.y + 8.0) break;\n"
                       "        c += smoothstep(-fwidth(t), fwidth(t), t);\n"
                       "    }\n"
                       "    gl_FragColor = vec4(c);\n"
                       "}\n"}};
/* The rounds come of an int and a bool: with one of them alone no value is known. */
static const char switched_slopes[] =
    "#version 120\n"
    "uniform int value; uniform bool more; varying vec4 at;\n" SLOPES("(more ? value + 4 : value)");
#define SLOPED " + dFdx(at.x)"
#define SEARCH(more)                                                                               \
    "#version 120\n"                                                                               \
    "uniform int value; uniform float stop[40]; varying vec4 at;\n"                                \
    "void main() {\n"                                                                              \
    "    if (at.y < stop[0]) { gl_FragColor = vec4(stop[1]); return; }\n"                          \
    "    int i;\n"                                                                                 \
    "    for (i = 1; i < value; i++) if (at.x < stop[i]) break;\n"                                 \
    "    gl_FragColor = vec4((at.x - stop[i - 1]) / (stop[i] - stop[i - 1])" more ");\n"           \
    "}\n"
static const char search[] = SEARCH(""), sloped_search[] = SEARCH(SLOPED);
/* The same with a gradient's transform ahead of the search: more floats in conditions than a
 * program has candidates. */
#define PLACED_SEARCH(more)                                                                        \
    "#version 120\n"                                                                               \
    "uniform int value; uniform float stop[40]; uniform mat3 place; uniform vec4 low;\n"           \
    "varying vec4 at;\n"                                                                           \
    "void main() {\n"                                                                              \
    "    vec3 p = place * vec3(at.xy, 1.0);\n"                                                     \
    "    if (p.x < low.x || p.y < low.y || p.z < low.z) { gl_FragColor = low; return; }\n"         \
    "    int i;\n"                                                                                 \
    "    for (i = 1; i < value; i++) if (p.x < stop[i]) break;\n"                                  \
    "    gl_FragColor = vec4((p.x - stop[i - 1]) / (stop[i] - stop[i - 1])" more ");\n"            \
    "}\n"
static const char placed_search[] = PLACED_SEARCH(""),
                  sloped_placed_search[] = PLACED_SEARCH(SLOPED);
/* A gradient in a loop that each pixel leaves by itself, whatever the value. */
static const char pixel_slopes[] = "#version 120\n"
                                   "uniform int value; varying vec4 at;\n"
                                   "void main() {\n"
                                   "    vec4 c = at;\n"
                                   "    while (c.x < c.y) c += abs(dFdx(c)) + 0.125;\n"
                                   "    gl_FragColor = value == 3 ? c : c.wzyx;\n"
                                   "}\n";

static GLuint shader(GLenum stage, const char *text)
{
    const GLuint name = GL(CreateShader)(stage);
    GLint ok = 0;
    GL(ShaderSource)(name, 1, &text, NULL);
    GL(CompileShader)(name);
    GL(GetShaderiv)(name, GL_COMPILE_STATUS, &ok);
    CHECK(ok);
    return name;
}
static GLuint linked(const char *vertices, const char *fragment)
{
    const GLuint name = GL(CreateProgram)();
    GLint ok = 0;
    GL(AttachShader)(name, shader(GL_VERTEX_SHADER, vertices));
    GL(AttachShader)(name, shader(GL_FRAGMENT_SHADER, fragment));
    GL(LinkProgram)(name);
    GL(GetProgramiv)(name, GL_LINK_STATUS, &ok);
    CHECK(ok);
    return name;
}
/* begin's image is the sampler STILL's. */
enum { STILL_UNIT = 3 };
static GLuint program(const char *fragment)
{
    const GLuint name = linked(vertex, fragment);
    GL(UseProgram)(name);
    GL(Uniform1i)(GL(GetUniformLocation)(name, "still"), STILL_UNIT);
    return name;
}
/* A WIDTH x HEIGHT image, new, bound to UNIT: with its levels and repeated, or linear and clamped. */
static void image(GLenum unit, GLsizei width, GLsizei height, bool levels)
{
    const GLint wrap = levels ? GL_REPEAT : GL_CLAMP_TO_EDGE;
    GLuint name;
    GL(GenTextures)(1, &name);
    GL(ActiveTexture)(unit);
    GL(BindTexture)(GL_TEXTURE_2D, name);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, levels);
    GL(TexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                      levels ? GL_NEAREST_MIPMAP_NEAREST : GL_LINEAR);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, levels ? GL_NEAREST : GL_LINEAR);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
    GL(ActiveTexture)(GL_TEXTURE0);
}

static struct pipe_frontend_screen frontend;
static GLuint other_program;
/* A context whose vertex arrays are one triangle over the whole target. */
static struct st_context *begin(struct st_context *share)
{
    static const GLfloat position[3][2] = {{-1, -1}, {3, -1}, {-1, 3}},
                         at[3][4] = {{0, 0, 0, 1}, {2, 0, 1, 1}, {0, 2, 1, 1}};
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, share);
    context = (struct poulsback_context *)st->pipe;
    gl_target(1024);
    image(GL_TEXTURE0 + STILL_UNIT, 64, 64, false);
    GL(VertexPointer)(2, GL_FLOAT, 0, position);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(TexCoordPointer)(4, GL_FLOAT, 0, at);
    GL(EnableClientState)(GL_TEXTURE_COORD_ARRAY);
    other_program = program(plain);
    return st;
}
static void end(struct st_context *st)
{
    GL(Finish)();
    CHECK(GL(GetError)() == GL_NO_ERROR && !context->error);
    CHECK(st_api_make_current(NULL, NULL, NULL));
    st_destroy_context(st);
}
static void draw(void)
{
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
}
static void draw_value(GLuint name, GLint value)
{
    GL(UseProgram)(name);
    GL(Uniform1i)(GL(GetUniformLocation)(name, "value"), value);
    draw();
}
static void count_reset(void)
{
    memset(&count, 0, sizeof(count));
}
/* What comes before a case's draw in its frame. */
enum place { FIRST, AFTER_CLEAR, AFTER_DRAW, PLACES };
static const char *const place_name[PLACES] = {"the first draw", "after a clear",
                                               "after another draw"};
static void frame_begin(enum place place)
{
    CHECK(!context->frame);
    if (place == AFTER_CLEAR)
        GL(Clear)(GL_COLOR_BUFFER_BIT);
    if (place == AFTER_DRAW) {
        GL(UseProgram)(other_program);
        draw();
    }
}

static unsigned failed;
static void expect(const char *what, unsigned folds, unsigned twins, unsigned generic,
                   unsigned skipped)
{
    const bool ok = count.folds == folds && count.twins == twins && count.generic == generic &&
                    count.skipped == skipped;
    printf("%s: %s, %s: %u of %u value and %u of %u twin variants made, %u of %u draws left to "
           "the program, %u of %u skipped\n",
           ok ? "ok" : "FAILED", title, what, count.folds, folds, count.twins, twins, count.generic,
           generic, count.skipped, skipped);
    failed += !ok;
}

/* One draw a frame, whose value changes between the frames: each new value has its variant in its
 * own frame, an earlier one is found again. */
static void between_frames(const char *text, const GLint values[4], unsigned distinct)
{
    for (enum place place = 0; place < PLACES; place++) {
        struct st_context *st = begin(NULL);
        const GLuint name = program(text);
        image(GL_TEXTURE0, 100, 60, true);
        GL(Finish)();
        count_reset();
        for (unsigned frame = 0; frame < 4; frame++) {
            frame_begin(place);
            draw_value(name, values[frame]);
            GL(Flush)();
        }
        expect(place_name[place], distinct, 0, 0, 0);
        end(st);
    }
}
/* Two values in one frame, the same two in each: the second one's variant waits for the next frame,
 * and the program draws once, or the draw is SKIPPED where the backend refuses the program. */
static void between_draws(const char *text, GLint low, GLint high, unsigned skipped)
{
    for (enum place place = 0; place < PLACES; place++) {
        struct st_context *st = begin(NULL);
        const GLuint name = program(text);
        image(GL_TEXTURE0, 100, 60, true);
        GL(Finish)();
        count_reset();
        for (unsigned frame = 0; frame < 4; frame++) {
            frame_begin(place);
            draw_value(name, low);
            draw_value(name, high);
            GL(Flush)();
            if (count.folds != MIN2(frame + 1u, 2u)) {
                printf("FAILED: %s, %s: %u variants after frame %u\n", title, place_name[place],
                       count.folds, frame + 1u);
                failed++;
            }
        }
        expect(place_name[place], 2, 0, 1, skipped);
        end(st);
    }
}
/* Switches that are floats, as a program has them that serves every state of a fixed pipeline: 0.0
 * and 1.0 have variants, any other value, -0.0 too, leaves the dword to the program. Three of them
 * choose what the program reads of the vertex program's outputs. */
static const char switched_vertex[] =
    "#version 120\n"
    "varying vec4 at, one, two, three;\n"
    "void main() {\n"
    "    gl_Position = gl_Vertex; at = gl_MultiTexCoord0;\n"
    "    one = at * at; two = at * gl_Vertex; three = gl_Vertex * gl_Vertex;\n"
    "}\n";
static const char switched[] = "#version 120\n"
                               "uniform float a, b, c, d; varying vec4 at, one, two, three;\n"
                               "void main() {\n"
                               "    vec4 v = at;\n"
                               "    if (a > 0.5) v = v.wzyx * one;\n"
                               "    if (b > 0.5) v = v * two + vec4(0.25);\n"
                               "    if (c > 0.5) v = fract(v * three);\n"
                               "    if (d > 0.5 && v.w < 0.5) discard;\n"
                               "    gl_FragColor = v;\n"
                               "}\n";
static void draw_switches(GLuint name, unsigned on)
{
    static const char *const uniform[4] = {"a", "b", "c", "d"};
    GL(UseProgram)(name);
    for (unsigned k = 0; k < ARRAY_SIZE(uniform); k++)
        GL(Uniform1f)(GL(GetUniformLocation)(name, uniform[k]), on >> k & 1u ? 1.0f : 0.0f);
    draw();
}
/* SETS sets of switches in every frame: one variant a frame, until each has its own or the budget
 * is spent. What is left to the program after that, in the last frame, is LEFT draws, and the vertex
 * program is linked no more, though the variants read eight different sets of its outputs. DISCARD
 * draws are in the pass of a discard: those whose switch for it is on, and the program's. */
static void switch_sets(const char *what, unsigned sets, unsigned compiles, unsigned left,
                        unsigned discard)
{
    struct st_context *st = begin(NULL);
    const GLuint name = linked(switched_vertex, switched);
    GL(Finish)();
    unsigned folds = 0;
    for (unsigned frame = 0; frame < 40; frame++) {
        count_reset();
        for (unsigned k = 0; k < sets; k++)
            draw_switches(name, k);
        GL(Flush)();
        folds += count.folds;
        CHECK(count.folds <= 1 && !count.skipped);
    }
    const bool ok =
        folds == compiles && count.generic == left && !count.links && count.discard == discard;
    printf("%s: %s, %s: %u of %u variants, %u of %u draws left to the program, "
           "%u links in the last frame, %u of %u draws with a discard\n",
           ok ? "ok" : "FAILED", title, what, folds, compiles, count.generic, left, count.links,
           count.discard, discard);
    failed += !ok;
    end(st);
}
static void switch_values(void)
{
    static const GLfloat other[] = {-0.0f, 0.5f, 2.0f, -1.0f};
    struct st_context *st = begin(NULL);
    const GLuint name = linked(switched_vertex, switched);
    GL(Finish)();
    count_reset();
    for (unsigned k = 0; k < ARRAY_SIZE(other); k++) {
        GL(UseProgram)(name);
        for (const char *u = "a\0b\0c\0d\0"; *u; u += 2)
            GL(Uniform1f)(GL(GetUniformLocation)(name, u), other[k]);
        draw();
        GL(Flush)();
        CHECK(!context->bound[FS]->u.fs.fold_current);
    }
    expect("other values", 0, 0, 0, 0);
    count_reset();
    for (unsigned k = 0; k < 2; k++) {
        draw_switches(name, 15u * k);
        draw_switches(name, 15u * k);
        GL(Flush)();
    }
    draw_switches(name, 15);
    GL(Flush)();
    expect("0.0, then 1.0", 2, 0, 1, 0);
    end(st);
}
/* FRAMES frames in which PROGRAMS programs of TEXT draw once each, with VALUES values in turn (0: a
 * new one each time), each for HOLD frames. MIXED: every other frame begins with another draw. The
 * variants expected after 16 frames (EARLY) and in the end. */
enum { FRAMES = 1000 };
static void over_frames(const char *what, const char *text, unsigned programs, unsigned values,
                        unsigned hold, bool mixed, unsigned early, unsigned all, unsigned generic,
                        unsigned skipped)
{
    struct st_context *st = begin(NULL);
    GLuint name[3];
    CHECK(programs <= ARRAY_SIZE(name));
    for (unsigned k = 0; k < programs; k++)
        name[k] = program(text);
    image(GL_TEXTURE0, 100, 60, true);
    GL(Finish)();
    count_reset();
    for (unsigned frame = 0; frame < FRAMES; frame++) {
        const unsigned before = count.folds, step = frame / hold;
        frame_begin(mixed && frame % 2 ? AFTER_DRAW : FIRST);
        for (unsigned k = 0; k < programs; k++)
            draw_value(name[k], 10 + (GLint)(values ? step % values : step));
        GL(Flush)();
        if (count.folds - before > programs) {
            printf("FAILED: %s, %s: %u variants in frame %u\n", title, what, count.folds - before,
                   frame + 1u);
            failed++;
        }
        if (frame == 15 && count.folds != early) {
            printf("FAILED: %s, %s: %u of %u variants in 16 frames\n", title, what, count.folds,
                   early);
            failed++;
        }
    }
    expect(what, all, 0, generic, skipped);
    end(st);
}
/* A new value has its variant at once where the program's read makes its level in USE inside the if,
 * and in its second frame with another texture, whose level the unit takes. */
static void level_then_none(void)
{
    struct st_context *st = begin(NULL);
    const GLuint name = program(read_unless);
    image(GL_TEXTURE0, 100, 60, true);
    GL(Finish)();
    count_reset();
    for (GLint frame = 0; frame < 3; frame++) {
        if (frame == 2)
            image(GL_TEXTURE0, 64, 64, false);
        draw_value(name, 10 + frame);
        GL(Flush)();
    }
    expect("then another texture", 2, 0, 1, 0);
    end(st);
}
/* New programs in one frame, each with its first value: every one has its variant in that frame,
 * and the program itself draws nothing. */
static void first_values(void)
{
    enum { PROGRAMS = 5 };
    for (enum place place = 0; place < PLACES; place++) {
        struct st_context *st = begin(NULL);
        GLuint name[PROGRAMS];
        for (unsigned k = 0; k < PROGRAMS; k++)
            name[k] = program(chosen);
        GL(Finish)();
        count_reset();
        frame_begin(place);
        for (unsigned k = 0; k < PROGRAMS; k++)
            draw_value(name[k], 7);
        GL(Flush)();
        expect(place_name[place], PROGRAMS, 0, 0, 0);
        end(st);
    }
}
/* A program's first value draws once and never again. It has its variant; the steady one that comes
 * after it has its own in its second frame. */
static void first_value_once(void)
{
    for (enum place place = 0; place < PLACES; place++) {
        struct st_context *st = begin(NULL);
        const GLuint name = program(chosen);
        GL(Finish)();
        count_reset();
        for (unsigned frame = 0; frame < 5; frame++) {
            frame_begin(place);
            draw_value(name, frame ? 7 : 100);
            GL(Flush)();
            if (count.folds != (frame < 2 ? 1u : 2u) || count.generic != (frame ? 1u : 0u)) {
                printf("FAILED: %s, %s: %u variants, %u draws of the program after frame %u\n",
                       title, place_name[place], count.folds, count.generic, frame + 1u);
                failed++;
            }
        }
        expect(place_name[place], 2, 0, 1, 0);
        end(st);
    }
}
/* A new program's loop with two bounds in its first frame. The first bound takes the frame's one
 * compile, though the program could draw it whole. The second one needs a variant at once and gets
 * none: the program draws it, and the budget cuts its loop. Both have variants from the second
 * frame on, and no loop is cut. */
static void loop_after_first_value(void)
{
    for (enum place place = 0; place < PLACES; place++) {
        struct st_context *st = begin(NULL);
        const GLuint name = program(loop);
        GL(Finish)();
        for (unsigned frame = 0; frame < 4; frame++) {
            count_reset();
            frame_begin(place);
            draw_value(name, 2);
            draw_value(name, 25);
            GL(Flush)();
            char what[64];
            snprintf(what, sizeof(what), "%s, frame %u", place_name[place], frame + 1u);
            expect(what, frame < 2, 0, !frame, 0);
            if (!count.cut != !!frame) {
                printf("FAILED: %s, %s: %u loops cut\n", title, what, count.cut);
                failed++;
            }
        }
        end(st);
    }
}
/* A program's first value whose variant is refused as it is made. That was the one compile at first
 * sight: the next value waits for its second frame like any later one, and the refused value is not
 * tried again. */
static void first_value_refused(void)
{
    for (enum place place = 0; place < PLACES; place++) {
        struct st_context *st = begin(NULL);
        const GLuint name = program(chosen);
        GL(Finish)();
        count_reset();
        refuse = "the test";
        for (unsigned frame = 0; frame < 5; frame++) {
            frame_begin(place);
            if (frame)
                draw_value(name, 7);
            draw_value(name, 100);
            GL(Flush)();
            CHECK(!refuse);
            /* the program draws 100 in every frame, and 7 in that value's first */
            const unsigned folds = frame < 2 ? 1 : 2, generic = frame + 1u + (frame > 0);
            if (count.folds != folds || count.generic != generic) {
                printf("FAILED: %s, %s: %u of %u compiles, %u of %u draws of the program after "
                       "frame %u\n",
                       title, place_name[place], count.folds, folds, count.generic, generic,
                       frame + 1u);
                failed++;
            }
        }
        expect(place_name[place], 2, 0, 6, 0);
        end(st);
    }
}
/* A value whose variant fails for want of memory is tried again, and has it then: the refused
 * program's value, which nothing else draws. */
static void variant_without_memory(void)
{
    struct st_context *st = begin(NULL);
    const GLuint name = program(slopes);
    GL(Finish)();
    count_reset();
    refuse = "memory";
    draw_value(name, 2);
    CHECK(!refuse);
    draw_value(name, 2);
    draw_value(name, 2);
    GL(Flush)();
    expect("refused program", 2, 0, 1, 1);
    end(st);
}
/* In each frame DECOYS values that never come again, each followed by the same steady one: the
 * program's first value gets a variant, and then only the steady one, in the second frame. That
 * asks for a note that is free when the second frame begins, as a new value comes first there. With
 * all notes taken (OVER) that value replaces one by its hash, now and then the steady one's, which
 * then takes a few frames more. */
static void decoys(const char *what, unsigned decoys, bool over)
{
    enum { DECOY_FRAMES = 64, STEADY = 7 };
    struct st_context *st = begin(NULL);
    const GLuint name = program(chosen);
    GLint fresh = 100;
    unsigned folded = 0; /* the frame that made the second variant */
    GL(Finish)();
    count_reset();
    for (unsigned frame = 1; frame <= DECOY_FRAMES; frame++) {
        for (unsigned k = 0; k < decoys; k++) {
            draw_value(name, fresh++);
            draw_value(name, STEADY);
        }
        GL(Flush)();
        CHECK(count.folds);
        folded = folded || count.folds < 2u ? folded : frame;
    }
    const unsigned generic = DECOY_FRAMES * decoys + decoys - 1u;
    printf("%s: %s, second variant in frame %u\n", title, what, folded);
    if (over) {
        CHECK(count.folds == 2 && folded >= 2 && folded <= 16 && !count.skipped);
        CHECK(count.generic >= generic && count.generic <= generic + (folded - 2u) * decoys);
    } else {
        failed += folded != 2;
        expect(what, 2, 0, generic, 0);
    }
    end(st);
}
/* A steady value among ones that never come again, as many as leave it its note until the second
 * frame, where it has its variant, as the program's first value had in the first: program after
 * program over the same notes. */
static void among_decoys(void)
{
    enum { PROGRAMS = 8, SIDE = (POULSBACK_FOLD_NOTES - 2u) / 3u, STEADY = 7 };
    struct st_context *st = begin(NULL);
    GLint fresh = 100;
    for (unsigned k = 0; k < PROGRAMS; k++) {
        const GLuint name = program(chosen);
        for (unsigned frame = 0; frame < 2; frame++) { /* the notes of the program before age */
            GL(Clear)(GL_COLOR_BUFFER_BIT);
            GL(Flush)();
        }
        count_reset();
        for (unsigned frame = 0; frame < 2; frame++) {
            for (unsigned n = 0; n < SIDE; n++)
                draw_value(name, fresh++);
            draw_value(name, STEADY);
            for (unsigned n = 0; n < SIDE; n++)
                draw_value(name, fresh++);
            GL(Flush)();
        }
        expect("before and after the steady one", 2, 0, 4u * SIDE, 0);
    }
    end(st);
}
/* Programs with a steady value each, not their first, beside one whose values pass its variants
 * and the notes: every steady value gets its variant, though a key may lose its note in a
 * frame. Which one does hangs on the hash, so there are many frames. */
static void among_many(void)
{
    enum { PROGRAMS = 8, MANY = 2u * POULSBACK_FOLD_NOTES, MANY_FRAMES = 256 };
    struct st_context *st = begin(NULL);
    const GLuint busy = program(chosen);
    GLuint name[PROGRAMS];
    for (unsigned k = 0; k < PROGRAMS; k++)
        draw_value(name[k] = program(chosen), 1);
    GL(Finish)();
    unsigned last = 0;
    for (unsigned frame = 0; frame < MANY_FRAMES; frame++) {
        for (unsigned n = 0; n < MANY; n++)
            draw_value(busy, 100 + (GLint)n);
        GL(UseProgram)(other_program); /* the last draw may still wait for one to join */
        draw();
        count_reset();
        for (unsigned k = 0; k < PROGRAMS; k++)
            draw_value(name[k], 7);
        GL(Flush)();
        last = count.generic;
    }
    printf(
        "%s: %s, more values than notes in every frame: %u of %u steady ones without a variant\n",
        last ? "FAILED" : "ok", title, last, (unsigned)PROGRAMS);
    failed += last != 0;
    end(st);
}
/* Reads of images of other sizes than the first one's get a coordinate of their own. Every other
 * frame the second image has the first one's size: another grouping, with a variant of its own. */
static void twins(void)
{
    for (enum place place = 0; place < PLACES; place++) {
        struct st_context *st = begin(NULL);
        const GLuint name = program(reads);
        GL(UseProgram)(name);
        GL(Uniform1i)(GL(GetUniformLocation)(name, "two"), 1);
        GL(Uniform1i)(GL(GetUniformLocation)(name, "three"), 2);
        image(GL_TEXTURE0, 300, 200, false);
        image(GL_TEXTURE2, 100, 60, false);
        GL(Finish)();
        count_reset();
        for (unsigned frame = 0; frame < 4; frame++) {
            image(GL_TEXTURE1, frame % 2 ? 300 : 100, frame % 2 ? 200 : 60, false);
            GL(Finish)(); /* the upload is no part of the frame */
            frame_begin(place);
            GL(UseProgram)(name);
            draw();
            GL(Flush)();
        }
        expect(place_name[place], 0, 2, 0, 0);
        end(st);
    }
}
/* A program that the backend refuses, with a new value and a new grouping in one draw: the value's
 * variant gets the frame's compile, and no draw is skipped. */
static void value_before_twin(void)
{
    struct st_context *st = begin(NULL);
    const GLuint name = program(reads_beside);
    GL(UseProgram)(name);
    GL(Uniform1i)(GL(GetUniformLocation)(name, "two"), 1);
    GL(Uniform1i)(GL(GetUniformLocation)(name, "three"), 2);
    image(GL_TEXTURE0, 100, 60, true);
    image(GL_TEXTURE1, 300, 200, false);
    image(GL_TEXTURE2, 100, 60, false);
    GL(Finish)();
    count_reset();
    for (unsigned frame = 0; frame < 4; frame++) {
        draw_value(name, 10 + (GLint)frame);
        GL(Flush)();
    }
    expect("the first draw", 4, 0, 0, 0);
    end(st);
}
/* A program that takes a search of an array as a loop draws whatever the number of rounds, and its
 * variants go by that number, not by the floats in its conditions: one for a number small enough to
 * unroll, none that comes again. */
static void searches(const char *text)
{
    struct st_context *st = begin(NULL);
    const GLuint name = program(text);
    GL(Finish)();
    count_reset();
    draw_value(name, 4);
    GL(Flush)();
    expect("few rounds", 1, 0, 0, 0);
    count_reset();
    for (unsigned k = 0; k < 4; k++) {
        GL(Uniform1f)(GL(GetUniformLocation)(name, "stop"), (GLfloat)(k & 1u));
        GL(Uniform4f)(GL(GetUniformLocation)(name, "low"), (GLfloat)(k & 2u), 0.0f, 0.0f, 0.0f);
        draw_value(name, 4);
    }
    GL(Flush)();
    expect("other floats", 0, 0, 0, 0);
    end(st);
}
/* A program refused at its creation draws by its values' variants alone. All values of its first
 * frame have theirs there, as nothing else draws them. Then only the uniform changes, no other
 * state: a value that a variant draws and one that none can follow each other in both orders, and
 * each draw goes by its own value. The refused one compiles once. */
static void refused_program(const char *text)
{
    static const GLint order[2][6] = {{4, MANY_ROUNDS, 4, MANY_ROUNDS, MANY_ROUNDS, 4},
                                      {MANY_ROUNDS, 4, MANY_ROUNDS, 4, 4, MANY_ROUNDS}};
    for (enum place place = 0; place < PLACES; place++) {
        struct st_context *st = begin(NULL);
        const GLuint three = program(text);
        GL(Finish)();
        count_reset();
        frame_begin(place);
        for (GLint value = 3; value < 6; value++)
            draw_value(three, value);
        GL(Flush)();
        expect(place_name[place], 3, 0, 0, 0);
        for (unsigned way = 0; way < 2; way++)
            for (unsigned flush = 0; flush < 2; flush++) {
                const GLuint name = program(text);
                GL(Finish)();
                frame_begin(place);
                GL(UseProgram)(name);
                unsigned skips = 0;
                count_reset();
                for (unsigned k = 0; k < ARRAY_SIZE(order[0]); k++) {
                    GL(Uniform1i)(GL(GetUniformLocation)(name, "value"), order[way][k]);
                    draw();
                    if (flush)
                        GL(Flush)();
                    skips += order[way][k] == MANY_ROUNDS;
                    if (count.skipped != skips) {
                        printf("FAILED: %s, %s: %u of %u draws skipped after value %d\n", title,
                               place_name[place], count.skipped, skips, order[way][k]);
                        failed++;
                    }
                }
                GL(Flush)();
                expect(way ? "refused, then drawn" : "drawn, then refused", 2, 0, 3, 3);
            }
        end(st);
    }
}
/* The variants go by the int and the bool together: as many pairs as a refused program keeps
 * variants all draw in every frame, and each compiles once. */
static void value_pairs(void)
{
    for (enum place place = 0; place < PLACES; place++) {
        struct st_context *st = begin(NULL);
        const GLuint name = program(switched_slopes);
        GL(Finish)();
        count_reset();
        for (unsigned frame = 0; frame < 4; frame++) {
            frame_begin(place);
            GL(UseProgram)(name);
            for (unsigned k = 0; k < POULSBACK_FOLD_SLOTS; k++) {
                GL(Uniform1i)(GL(GetUniformLocation)(name, "more"), k & 1u);
                draw_value(name, 2 + (GLint)(k >> 1));
            }
            GL(Flush)();
        }
        expect(place_name[place], POULSBACK_FOLD_SLOTS, 0, 0, 0);
        end(st);
    }
}
/* Draws in a corner only: an unrolled loop over the whole target takes a job, and so a frame of the
 * context, for a few draws. */
static void small_draws(void)
{
    GL(Enable)(GL_SCISSOR_TEST);
    GL(Scissor)(0, 0, 16, 16);
}
/* One value more than a refused program keeps variants, all in every frame: the budget is spent on
 * them within the first two frames, and from then on one draw a frame is skipped. A refilled
 * compile gives the skipped value a place, which the next one in the frame's order loses: only
 * where that is the first one, which has drawn by then, is no draw of the frame skipped. */
static void one_value_more(void)
{
    enum { VALUES = POULSBACK_FOLD_SLOTS + 1u, MORE_FRAMES = 720 };
    struct st_context *st = begin(NULL);
    const GLuint name = program(slopes);
    small_draws();
    GL(Finish)();
    count_reset();
    for (unsigned frame = 0; frame < MORE_FRAMES; frame++) {
        const unsigned skipped = count.skipped;
        for (unsigned k = 0; k < VALUES; k++)
            draw_value(name, 2 + (GLint)k);
        GL(Flush)();
        if (count.skipped - skipped > 1u) {
            printf("FAILED: %s: %u draws skipped in frame %u\n", title, count.skipped - skipped,
                   frame + 1u);
            failed++;
        }
    }
    expect("720 frames", 16 + (MORE_FRAMES - 1) / 64, 0, MORE_FRAMES - 2, MORE_FRAMES - 2);
    end(st);
}
/* The refused programs of a context share the compiles of a frame, beside the first of each: of 30
 * new values in one frame 10 and 16 have their variants there and the others in the next, from
 * which on all draw. */
static void shared_frame(void)
{
    enum { PROGRAMS = 10, VALUES = 3 };
    struct st_context *st = begin(NULL);
    GLuint name[PROGRAMS];
    for (unsigned k = 0; k < PROGRAMS; k++)
        name[k] = program(slopes);
    small_draws();
    GL(Finish)();
    for (unsigned frame = 0; frame < 3; frame++) {
        static const unsigned compiles[3] = {26, 4, 0};
        static const char *const what[3] = {"the first frame", "the second", "the third"};
        count_reset();
        for (unsigned k = 0; k < PROGRAMS; k++)
            for (GLint value = 0; value < VALUES; value++)
                draw_value(name[k], 2 + value);
        GL(Flush)();
        const unsigned skipped = frame ? 0 : PROGRAMS * VALUES - compiles[0];
        expect(what[frame], compiles[frame], 0, skipped, skipped);
    }
    end(st);
}
/* A program that no value saves: a value compiles once, however often it draws, and new ones as
 * the budget has it. Of many in one frame the first compiles and four more, as each of these counts
 * as four. Without a value to fold nothing compiles. */
static const char no_value[] = "#version 120\n"
                               "varying vec4 at;\n"
                               "void main() {\n"
                               "    vec4 c = at;\n"
                               "    while (c.x < c.y) c += abs(dFdx(c)) + 0.125;\n"
                               "    gl_FragColor = c;\n"
                               "}\n";
static void refused_for_good(void)
{
    over_frames("one value", pixel_slopes, 1, 1, 1, false, 1, 1, FRAMES, FRAMES);
    over_frames("a new value each", pixel_slopes, 1, 0, 1, false, 16, 31, FRAMES, FRAMES);
    struct st_context *st = begin(NULL);
    const GLuint name = program(pixel_slopes), none = program(no_value);
    GL(Finish)();
    count_reset();
    for (GLint value = 0; value < 100; value++)
        draw_value(name, 10 + value);
    GL(Flush)();
    expect("100 values in one frame", 5, 0, 100, 100);
    count_reset();
    GL(UseProgram)(none);
    for (unsigned k = 0; k < 100; k++)
        draw();
    GL(Flush)();
    expect("no value", 0, 0, 0, 100);
    end(st);
}
/* What the driver writes to stderr from log_begin() to log_end(). */
static char log_text[16384];
static FILE *log_file;
static int log_console;
static void log_begin(void)
{
    log_file = tmpfile();
    log_console = dup(STDERR_FILENO);
    CHECK(log_file && log_console >= 0 && dup2(fileno(log_file), STDERR_FILENO) >= 0);
}
static void log_end(void)
{
    CHECK(dup2(log_console, STDERR_FILENO) >= 0 && !close(log_console));
    rewind(log_file);
    log_text[fread(log_text, 1, sizeof(log_text) - 1u, log_file)] = 0;
    fclose(log_file);
}
/* The programs refused for good that TEXT's link counts, and whether it writes the refusal's line
 * to the log. */
static unsigned link_refused(const char *text, bool *line)
{
    log_begin();
    count_reset();
    (void)program(text);
    log_end();
    *line = strstr(log_text, "poulsback: fragment program refused: derivatives\n") != NULL;
    return count.refused;
}
/* A refusal is named and counted at the link where no value can change it, and only there. */
static void refusal_named(void)
{
    struct st_context *st = begin(NULL);
    bool line;
    const unsigned none = link_refused(no_value, &line);
    if (none != 1 || !line) {
        printf("FAILED: %s: without a value %u refusals counted, %s line\n", title, none,
               line ? "a" : "no");
        failed++;
    }
    const unsigned some = link_refused(slopes, &line);
    if (some || line) {
        printf("FAILED: %s: with a value %u refusals counted, %s line\n", title, some,
               line ? "a" : "no");
        failed++;
    }
    end(st);
}
/* An alpha test, which the backend is made to refuse: on or off. */
static const char refused_test[] = "the alpha test";
static void test_refused(bool on)
{
    refused_alpha = on ? refused_test : NULL;
    (on ? GL(Enable) : GL(Disable))(GL_ALPHA_TEST);
    GL(AlphaFunc)(GL_GREATER, 0.5f);
}
/* A state that the variant's own program refuses names that reason, not the one of the program's
 * creation. The variant stays, and draws again without the state. */
static void refused_by_state(void)
{
    struct st_context *st = begin(NULL);
    const GLuint name = program(slopes);
    GL(Finish)();
    count_reset();
    draw_value(name, 4);
    test_refused(true);
    for (unsigned k = 0; k < 3; k++)
        draw_value(name, 4);
    if (!count.skip || strcmp(count.skip, refused_test)) {
        printf("FAILED: %s: skipped for \"%s\"\n", title, count.skip ? count.skip : "nothing");
        failed++;
    }
    test_refused(false);
    draw_value(name, 4);
    GL(Flush)();
    expect("an alpha test refused", 1, 0, 0, 3);
    end(st);
}
/* Two reasons in turn, the program's own for a value that nothing draws and a variant's by
 * its state: each has one line for each program, however many frames repeat them. */
static void reasons_in_turn(void)
{
    enum { PROGRAMS = 2, ROUNDS = 50 };
    static const char line[] = "poulsback: draw skipped: ";
    struct st_context *st = begin(NULL);
    const GLuint name[PROGRAMS] = {program(slopes), program(slopes)};
    GL(Finish)();
    test_refused(true);
    count_reset();
    log_begin();
    for (unsigned frame = 0; frame < ROUNDS; frame++) {
        for (unsigned k = 0; k < PROGRAMS; k++) {
            draw_value(name[k], 4);
            draw_value(name[k], MANY_ROUNDS);
        }
        GL(Flush)();
    }
    log_end();
    unsigned lines = 0;
    for (const char *at = log_text; (at = strstr(at, line)); at += sizeof(line) - 1u)
        lines++;
    if (lines != 2u * PROGRAMS) {
        printf("FAILED: %s: %u lines for %u reasons\n", title, lines, 2u * PROGRAMS);
        failed++;
    }
    test_refused(false);
    expect("50 frames", 2u * PROGRAMS, 0, ROUNDS * PROGRAMS, 2u * ROUNDS * PROGRAMS);
    end(st);
}
static void none_made(const char *what)
{
    if (count.made) {
        printf("FAILED: %s: %u programs made for %s\n", title, count.made, what);
        failed++;
    }
}
/* A program refused at its creation, whose value's variant keeps an if by pixel round a loop: under
 * an alpha test the program's form without that guard draws. */
static void guarded_variant(void)
{
    static const char text[] = "#version 120\n"
                               "uniform int value; varying vec4 at;\n"
                               "void main() {\n"
                               "    vec4 c = at;\n"
                               "    if (at.x < at.y)\n"
                               "        for (int i = 0; i < value; i++) c = c * 0.75 + at;\n"
                               "    gl_FragColor = c;\n"
                               "}\n";
    struct st_context *st = begin(NULL);
    refuse = "the test";
    const GLuint name = program(text);
    GL(Finish)();
    CHECK(!refuse);
    count_reset();
    draw_value(name, 200);
    expect("a plain draw", 1, 0, 0, 0);
    GL(AlphaFunc)(GL_GREATER, 0.5f);
    GL(Enable)(GL_ALPHA_TEST);
    draw_value(name, 200);
    GL(Disable)(GL_ALPHA_TEST);
    GL(Flush)();
    expect("an alpha test", 1, 0, 0, 0);
    end(st);
}
/* Under a polygon stipple, or as point sprites whatever the units, a refused program compiles
 * nothing: neither form knows the values. */
static void refused_unfolded(void)
{
    static const char units[] = "#version 120\n"
                                "varying vec4 at;\n"
                                "void main() {\n"
                                "    gl_Position = gl_Vertex; at = gl_MultiTexCoord0;\n"
                                "    gl_TexCoord[0] = at; gl_TexCoord[1] = at.wzyx;\n"
                                "}\n",
                      both[] = "#version 120\n"
                               "uniform int value; uniform float stop[40]; varying vec4 at;\n"
                               "void main() {\n"
                               "    vec2 p = gl_TexCoord[0].xy + gl_TexCoord[1].yx;\n"
                               "    if (at.y < stop[0]) { gl_FragColor = vec4(stop[1]); return; }\n"
                               "    int i;\n"
                               "    for (i = 1; i < value; i++) if (p.x < stop[i]) break;\n"
                               "    gl_FragColor = vec4(p.y - stop[i - 1]" SLOPED ");\n"
                               "}\n";
    GLubyte pattern[128];
    memset(pattern, 0x55, sizeof(pattern));
    struct st_context *st = begin(NULL);
    const GLuint name = linked(units, both);
    GL(Finish)();
    count_reset();
    draw_value(name, 4);
    expect("a plain draw", 1, 0, 0, 0);
    count_reset();
    GL(PolygonStipple)(pattern);
    GL(Enable)(GL_POLYGON_STIPPLE);
    for (unsigned k = 0; k < 10; k++)
        draw();
    GL(Disable)(GL_POLYGON_STIPPLE);
    expect("a polygon stipple", 0, 0, 0, 10);
    none_made("the stipple");
    count_reset();
    GL(Enable)(GL_POINT_SPRITE);
    for (unsigned k = 0; k < 10; k++) {
        for (unsigned unit = 0; unit < 2; unit++) {
            GL(ActiveTexture)(GL_TEXTURE0 + unit);
            GL(TexEnvi)(GL_POINT_SPRITE, GL_COORD_REPLACE, unit == k % 2u);
        }
        GL(DrawArrays)(GL_POINTS, 0, 3);
    }
    GL(Disable)(GL_POINT_SPRITE);
    expect("point sprites, two units in turn", 0, 0, 0, 10);
    none_made("the sprites");
    GL(ActiveTexture)(GL_TEXTURE0);
    count_reset();
    draw_value(name, 4);
    GL(Flush)();
    expect("a plain draw after them", 0, 0, 0, 0);
    end(st);
}
/* A program of eight to fifteen textures draws under a polygon stipple, whose pattern takes the
 * next unit. One of sixteen leaves none: refused by name, drawn without the stipple. */
static void stipple_beside(GLint textures)
{
    char source[1024], what[64];
    GLint units[16];
    GLubyte pattern[128];
    int at = snprintf(source, sizeof(source),
                      "#version 120\nuniform sampler2D t[%d]; varying vec4 at;\n"
                      "void main() {\n    gl_FragColor = texture2D(t[0], at.xy)",
                      textures);
    for (GLint u = 1; u < textures; u++)
        at += snprintf(source + at, sizeof(source) - (size_t)at, " + texture2D(t[%d], at.xy)", u);
    snprintf(source + at, sizeof(source) - (size_t)at, ";\n}\n");
    memset(pattern, 0x55, sizeof(pattern));
    struct st_context *st = begin(NULL);
    const GLuint name = program(source);
    for (GLint u = 0; u < textures; u++) {
        units[u] = u;
        image(GL_TEXTURE0 + (GLenum)u, 64, 64, false);
    }
    GL(Uniform1iv)(GL(GetUniformLocation)(name, "t"), textures, units);
    GL(PolygonStipple)(pattern);
    const unsigned refusals = textures == 16;
    for (unsigned stippled = 2; stippled--;) {
        (stippled ? GL(Enable) : GL(Disable))(GL_POLYGON_STIPPLE);
        count_reset();
        count.skip = "";
        draw();
        snprintf(what, sizeof(what), "%d textures, %s", textures,
                 stippled ? "a polygon stipple" : "none");
        expect(what, 0, 0, 0, stippled * refusals);
        CHECK(!strcmp(count.skip, stippled && refusals ? "polygon stipple sampler" : ""));
    }
    end(st);
}
static void stipple_beside_textures(void)
{
    struct st_context *st = begin(NULL);
    GLint limit;
    GL(GetIntegerv)(GL_MAX_TEXTURE_IMAGE_UNITS, &limit);
    CHECK(limit == 8);
    end(st);
    stipple_beside(8);
    stipple_beside(9);
    stipple_beside(15);
    stipple_beside(16);
}
/* What moves the context's count of frames: each frame it opens, once. */
static void counted(void)
{
    struct st_context *st = begin(NULL);
    const GLuint name = program(chosen), guarded = program(read_beside);
    image(GL_TEXTURE0, 100, 60, true);
    GL(Finish)();
    uint64_t frames = context->frames;
#define FRAME(...)                                                                                 \
    do {                                                                                           \
        CHECK(!context->frame);                                                                    \
        __VA_ARGS__;                                                                               \
        GL(Flush)();                                                                               \
        CHECK(!context->frame && context->frames == ++frames);                                     \
    } while (0)
    FRAME(draw_value(name, 1));
    FRAME(draw_value(name, 1), draw_value(name, 2));
    FRAME(GL(Clear)(GL_COLOR_BUFFER_BIT));
    FRAME(GL(Clear)(GL_COLOR_BUFFER_BIT), draw_value(name, 1));
    /* the clear drops the draw before it, not the frame */
    FRAME(draw_value(name, 1), GL(Clear)(GL_COLOR_BUFFER_BIT), draw_value(name, 2));
    /* a skipped draw beside another one, then alone after a clear */
    count_reset();
    FRAME(draw_value(guarded, 2), draw_value(guarded, 3));
    CHECK(count.skipped == 1);
    const GLuint again = program(read_beside);
    FRAME(draw_value(again, 2), GL(Clear)(GL_COLOR_BUFFER_BIT), draw_value(again, 3));
    CHECK(count.skipped == 2);
    GL(Flush)(); /* nothing to end */
    CHECK(context->frames == frames);
    /* another framebuffer ends the frame: two frames */
    draw_value(name, 1);
    gl_target(512);
    draw_value(name, 1);
    GL(Flush)();
    CHECK(context->frames == frames + 2u);
    end(st);
    printf("ok: %s\n", title);
}
/* A context made later counts from its own first frame, with variants of its own for the share
 * group's program. */
static void second_context(void)
{
    struct st_context *st = begin(NULL);
    const GLuint name = program(loop);
    for (unsigned frame = 0; frame < 100; frame++) {
        draw_value(name, 20 + (GLint)(frame % 2));
        GL(Flush)();
    }
    struct st_context *second = begin(st);
    CHECK(!context->frames);
    count_reset();
    for (unsigned frame = 0; frame < 4; frame++) {
        draw_value(name, 20 + (GLint)frame);
        GL(Flush)();
        CHECK(context->frames == frame + 1u);
    }
    expect("the first draw", 4, 0, 0, 0);
    end(second);
    CHECK(st_api_make_current(st, NULL, NULL));
    st_destroy_context(st);
}

/* LITERALS numbers of its own, each read once, and a discard with DISCARDS. */
static GLuint literal_program(unsigned literals, bool discards)
{
    char text[8192];
    int n = snprintf(text, sizeof(text),
                     "#version 120\nvarying vec4 at;\nvoid main() {\n%s"
                     "    vec4 c = at;\n",
                     discards ? "    if (at.x > at.y) discard;\n" : "");
    for (unsigned k = 0; k < literals; k += 4u) {
        n += snprintf(text + n, sizeof(text) - (size_t)n, "    c = c.yzwx + at * vec4(");
        for (unsigned i = k; i < k + 4u; i++)
            n += snprintf(text + n, sizeof(text) - (size_t)n, "%s0.%03u1", i > k ? ", " : "",
                          100u + (i < literals ? i : 0u));
        n += snprintf(text + n, sizeof(text) - (size_t)n, ");\n");
    }
    snprintf(text + n, sizeof(text) - (size_t)n, "    gl_FragColor = c;\n}\n");
    return program(text);
}
/* VECTORS vec4 uniforms and READS reads of images. */
static GLuint wide_program(unsigned vectors, unsigned reads_made, bool choice)
{
    char text[1024];
    snprintf(text, sizeof(text),
             "#version 120\n"
             "uniform vec4 u[%u]; uniform sampler2D s[%u]; uniform int value; varying vec4 at;\n"
             "void main() {\n"
             "    vec4 c = %s;\n"
             "    for (int i = 0; i < %u; i++) c += u[i] * at.wzyx;\n"
             "    for (int i = 0; i < %u; i++) c += texture2D(s[i], at.xy * float(i + 1));\n"
             "    gl_FragColor = c;\n"
             "}\n",
             vectors, reads_made, choice ? "value == 3 ? at : at.wzyx * 0.5" : "at", vectors,
             reads_made);
    const GLuint name = program(text);
    for (unsigned k = 0; k < reads_made; k++) {
        char sampler[8];
        snprintf(sampler, sizeof(sampler), "s[%u]", k);
        GL(Uniform1i)(GL(GetUniformLocation)(name, sampler), (GLint)k);
    }
    return name;
}
/* The target gets a stencil buffer, both faces write it with values of their own, a part of the target
 * is drawn and the blend reads its constant colour: the epilogue with the most constant words. */
static void two_sided_stencil(void)
{
    GLuint buffer;
    GL(GenRenderbuffers)(1, &buffer);
    GL(BindRenderbuffer)(GL_RENDERBUFFER, buffer);
    GL(RenderbufferStorage)(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8, 1024, 1024);
    GL(FramebufferRenderbuffer)(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_RENDERBUFFER,
                                buffer);
    CHECK(GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    GL(Enable)(GL_STENCIL_TEST);
    GL(StencilOp)(GL_KEEP, GL_KEEP, GL_REPLACE);
    GL(StencilFuncSeparate)(GL_FRONT, GL_ALWAYS, 1, 255);
    GL(StencilFuncSeparate)(GL_BACK, GL_ALWAYS, 2, 255);
    GL(Enable)(GL_SCISSOR_TEST);
    GL(Scissor)(100, 100, 500, 500);
    GL(Enable)(GL_BLEND);
    GL(BlendColor)(0.25f, 0.5f, 0.75f, 1.0f);
    GL(BlendFunc)(GL_CONSTANT_COLOR, GL_ONE);
}
/* A program that fills the constant words leaves none to an image the unit does not read itself, or
 * to the draw's epilogue. It is made again, with uniforms read from the draw's copy and literals made
 * where they are read: as many as the longest epilogue or an ordinary image needs, or all. Not where
 * it fits. Beside five images of two sizes, whose levels take all that a program can do without, the
 * stencil words of two sides, with a constant blend colour, find no room: the draw is refused. */
static void more_room(void)
{
    static const struct {
        const char *what;
        unsigned vectors, reads;
        GLsizei size; /* of the images; a POT one with no level the unit reads itself */
        bool levels, choice;
        unsigned literals;
        bool stencil; /* of two sides under a scissor, and a blend colour; else a discard */
        unsigned roomy, alive, skipped;
        bool stipple;
        unsigned wide; /* so many of the images are twice as wide: a level more each */
    } row[] = {
        {"an image the unit reads", 30, 1, 64, false, false, 0, false, 0, 0, 0},
        {"one it does not", 31, 1, 60, false, false, 0, false, 1, 1, 0},
        {"beside a uniform's value", 31, 1, 60, false, true, 0, false, 1, 1, 0},
        {"five with levels", 20, 5, 100, true, false, 0, false, 2, 1, 0},
        {"five alone", 1, 5, 100, true, false, 0, false, 0, 0, 0},
        {"five and the stencil", 1, 5, 100, true, false, 0, true, 3, 1, 0},
        {"five of two sizes and the stencil", 1, 5, 100, true, false, 0, true, 2, 1, 3, false, 1},
        {"six alone, no room", 1, 6, 100, true, false, 0, false, 2, 1, 3},
        {"125 literals and a discard", 0, 0, 0, false, false, 125, false, 0, 0, 0},
        {"126 literals and a discard", 0, 0, 0, false, false, 126, false, 1, 1, 0},
        {"127 literals and a discard", 0, 0, 0, false, false, 127, false, 1, 1, 0},
        {"122 literals and the stencil", 0, 0, 0, false, false, 122, true, 0, 0, 0},
        {"123 literals and the stencil", 0, 0, 0, false, false, 123, true, 1, 1, 0},
        {"118 literals, a discard and a stipple", 0, 0, 0, false, false, 118, false, 0, 0, 0, true},
        {"120 literals, a discard and a stipple", 0, 0, 0, false, false, 120, false, 1, 1, 0, true},
    };
    for (unsigned k = 0; k < ARRAY_SIZE(row); k++) {
        struct st_context *st = begin(NULL);
        for (unsigned u = 0; u < row[k].reads; u++)
            image(GL_TEXTURE0 + u, row[k].size << (u < row[k].wide), row[k].size, row[k].levels);
        GL(Finish)();
        count_reset();
        const GLuint name = row[k].literals
                                ? literal_program(row[k].literals, !row[k].stencil)
                                : wide_program(row[k].vectors, row[k].reads, row[k].choice);
        if (row[k].stencil)
            two_sided_stencil();
        if (row[k].stipple)
            GL(Enable)(GL_POLYGON_STIPPLE);
        for (unsigned frame = 0; frame < 3; frame++) {
            draw_value(name, 3);
            GL(Flush)();
        }
        GL(Finish)();
        const unsigned alive = !!roomy_alive[0] + !!roomy_alive[1] + !!roomy_alive[2];
        const bool ok =
            count.roomy == row[k].roomy && count.skipped == row[k].skipped && alive == row[k].alive;
        printf("%s: %s, %s: %u of %u programs with more room, %u of %u kept, %u of %u draws "
               "skipped (%s)\n",
               ok ? "ok" : "FAILED", title, row[k].what, count.roomy, row[k].roomy, alive,
               row[k].alive, count.skipped, row[k].skipped, count.skip ? count.skip : "-");
        GL(UseProgram)(0);
        GL(DeleteProgram)(name);
        failed += !ok;
        end(st);
        CHECK(!roomy_alive[0] && !roomy_alive[1] && !roomy_alive[2]);
    }
}
/* Six images with levels leave no program enough words, but each value reads two of them at most.
 * A value's variant comes before a program with more room, and still draws where such programs were
 * tried in vain: for the second value of the first frame, whose variant has to wait. */
static void variant_before_room(void)
{
    static const char text[] = "#version 120\n"
                               "uniform sampler2D s[6]; uniform int value; varying vec4 at;\n"
                               "void main() {\n"
                               "    vec4 c = at;\n"
                               "    for (int i = 0; i < 6; i++) {\n"
                               "        vec4 t = texture2D(s[i], at.xy * float(i + 1));\n"
                               "        if (value == i / 2) c += t;\n"
                               "    }\n"
                               "    gl_FragColor = c;\n"
                               "}\n";
    for (unsigned together = 0; together < 2; together++) {
        struct st_context *st = begin(NULL);
        const GLuint name = program(text);
        for (unsigned u = 0; u < 6; u++) {
            char sampler[8];
            snprintf(sampler, sizeof(sampler), "s[%u]", u);
            image(GL_TEXTURE0 + u, 100, 100, true);
            GL(Uniform1i)(GL(GetUniformLocation)(name, sampler), (GLint)u);
        }
        GL(Finish)();
        count_reset();
        for (unsigned frame = 0; frame < 4; frame++) {
            if (together)
                draw_value(name, 0);
            draw_value(name, together ? 1 : (GLint)(frame % 3u));
            GL(Flush)();
        }
        const unsigned roomy = together ? 2 : 0;
        if (count.roomy != roomy) {
            printf("FAILED: %s: %u of %u programs with more room\n", title, count.roomy, roomy);
            failed++;
        }
        /* the draw that is skipped was left to the program */
        expect(together ? "two in a frame" : "a frame each", together ? 2 : 3, 0, together,
               together);
        end(st);
    }
}
/* A projector that the arrays make 1 is left out of the program, but not of one with more room: the
 * draws after its first take it at once. */
static void projector_beside_room(void)
{
    struct st_context *st = begin(NULL);
    static const GLfloat position[3][3] = {{0, 0, 1}, {2, 0, 1}, {0, 2, 1}};
    image(GL_TEXTURE0, 60, 60, false);
    GL(TexCoordPointer)(3, GL_FLOAT, 0, position);
    const GLuint name =
        linked("#version 120\n"
               "void main() { gl_Position = gl_Vertex; gl_TexCoord[0] = gl_MultiTexCoord0; }\n",
               "#version 120\n"
               "uniform vec4 u[31]; uniform sampler2D image;\n"
               "void main() {\n"
               "    vec4 c = texture2DProj(image, gl_TexCoord[0]);\n"
               "    for (int i = 0; i < 31; i++) c = c.wxyz + u[i] * gl_TexCoord[0];\n"
               "    gl_FragColor = c;\n"
               "}\n");
    GL(UseProgram)(name);
    GL(Finish)();
    count_reset();
    for (unsigned frame = 0; frame < 4; frame++) {
        draw();
        GL(Flush)();
    }
    if (count.roomy != 1) {
        printf("FAILED: %s: %u of 1 programs with more room\n", title, count.roomy);
        failed++;
    }
    expect("four frames", 0, 0, 0, 0);
    end(st);
}
/* A program that keeps an if round its loops only in its variant without a projector: an alpha test
 * and a stencil write under a scissor take the form without the if, and other draws the variant. */
static void guard_without_projector(void)
{
    static const GLfloat position[3][3] = {{0, 0, 1}, {2, 0, 1}, {0, 2, 1}};
    for (unsigned stencil = 0; stencil < 2; stencil++) {
        struct st_context *st = begin(NULL);
        image(GL_TEXTURE0, 64, 64, false);
        GL(TexCoordPointer)(3, GL_FLOAT, 0, position);
        const GLuint name =
            linked("#version 120\n"
                   "void main() { gl_Position = gl_Vertex; gl_TexCoord[0] = gl_MultiTexCoord0; }\n",
                   "#version 120\n"
                   "uniform sampler2D image;\n"
                   "void main() { gl_FragColor = texture2DProj(image, gl_TexCoord[0]); }\n");
        GL(UseProgram)(name);
        GL(Finish)();
        count_reset();
        if (stencil)
            two_sided_stencil();
        GL(AlphaFunc)(GL_GREATER, 0.5f);
        unprojected_guarded = true;
        plain_stencil = 0;
        for (unsigned frame = 0; frame < 6; frame++) {
            (frame & 1u ? GL(Enable) : GL(Disable))(stencil ? GL_STENCIL_TEST : GL_ALPHA_TEST);
            draw();
            GL(Flush)();
        }
        const struct state *fs = context->bound[FS];
        const bool made = fs->u.fs.unproj[0].fragment, other = fs->u.fs.unguarded;
        GL(Finish)();
        const bool ok = made && other && !count.skipped && !plain_stencil;
        printf("%s: %s, %s: %u of 0 draws skipped (%s), %u plain, the variant %s, the form without "
               "the if %s\n",
               ok ? "ok" : "FAILED", title, stencil ? "a stencil write" : "an alpha test",
               count.skipped, count.skip ? count.skip : "-", plain_stencil,
               made ? "made" : "missing", other ? "made" : "missing");
        failed += !ok;
        unprojected_guarded = false;
        end(st);
    }
}
/* A program with 31 vec4 uniforms and an image that the unit does not read itself, in its four
 * forms, two draws each: point sprites, triangles, stippled ones, and sprites with another
 * coordinate replaced. Each form has its own program with more room, made once and with as few words
 * left free as if it were alone. */
static void forms_and_room(void)
{
    struct st_context *st = begin(NULL);
    const GLuint name =
        linked("#version 120\n"
               "void main() {\n"
               "    gl_Position = gl_Vertex; gl_TexCoord[0] = gl_TexCoord[1] = vec4(1.0);\n"
               "}\n",
               "#version 120\n"
               "uniform vec4 u[31]; uniform sampler2D image;\n"
               "void main() {\n"
               "    vec4 c = texture2D(image, gl_TexCoord[0].xy) + gl_TexCoord[1];\n"
               "    for (int i = 0; i < 31; i++) c = c.wxyz + u[i] * gl_TexCoord[0].yxyx;\n"
               "    gl_FragColor = c;\n"
               "}\n");
    GL(UseProgram)(name);
    image(GL_TEXTURE0, 60, 60, false);
    GL(Enable)(GL_POINT_SPRITE);
    GL(TexEnvi)(GL_POINT_SPRITE, GL_COORD_REPLACE, GL_TRUE);
    GL(PointSize)(8.0f);
    GL(Finish)();
    count_reset();
    uint32_t reserved = 0;
    for (unsigned k = 0; k < 8; k++) {
        if (k == 4)
            GL(Enable)(GL_POLYGON_STIPPLE);
        if (k == 6) {
            GL(ActiveTexture)(GL_TEXTURE1);
            GL(TexEnvi)(GL_POINT_SPRITE, GL_COORD_REPLACE, GL_TRUE);
            GL(ActiveTexture)(GL_TEXTURE0);
        }
        GL(DrawArrays)(k < 2 || k > 5 ? GL_POINTS : GL_TRIANGLES, 0, 3);
        GL(Flush)();
        if (!k)
            reserved = roomy_reserved;
        if (count.roomy != k / 2u + 1u || roomy_reserved != reserved) {
            printf("FAILED: %s, draw %u: %u of %u programs with more room, %u of %u words free\n",
                   title, k, count.roomy, k / 2u + 1u, roomy_reserved, reserved);
            failed++;
        }
    }
    expect("eight frames", 0, 0, 0, 0);
    end(st);
}
/* A stencil update under a scissor whose words neither the program nor its variant for a uniform's
 * value has: the variant is made again with more room, once, where no form of the program draws. It
 * stands aside where one does. What nothing draws is refused by name, and no draw goes without the
 * workaround. */
static void variant_and_room(void)
{
    static const struct {
        const char *what, *first, *roomy, *variant;
        bool
            later; /* the program and those with more room are refused in the second four frames alone */
        unsigned made, skipped;
    } row[] = {
        {"a program too long", "code size", NULL, NULL, false, 1, 0},
        {"a program of no words", "constants", "constants", NULL, false, 3, 0},
        {"a program that draws at times", "code size", "code size", NULL, true, 2, 0},
        {"nothing that draws", "code size", NULL, "constants", false, 3, 9},
    };
    for (unsigned k = 0; k < ARRAY_SIZE(row); k++) {
        struct st_context *st = begin(NULL);
        first_made = NULL;
        const GLuint name = wide_program(31, 1, true);
        image(GL_TEXTURE0, 64, 64, false);
        GL(Finish)();
        count_reset();
        two_sided_stencil();
        plain_stencil = 0;
        unsigned most = 0;
        for (unsigned frame = 0; frame < 12; frame++) {
            const bool now = !row[k].later || frame / 4u == 1u;
            first_refusal = now ? row[k].first : NULL;
            roomy_refusal = now ? row[k].roomy : NULL;
            variant_refusal = row[k].variant;
            if (frame % 4u == 2u) {
                GL(Disable)(GL_STENCIL_TEST);
                GL(Enable)(GL_ALPHA_TEST);
                GL(AlphaFunc)(GL_GREATER, 0.5f);
            }
            asked = 0;
            draw_value(name, 3);
            GL(Flush)();
            if (frame % 4u == 1u)
                most = MAX2(most, asked);
            GL(Enable)(GL_STENCIL_TEST);
            GL(Disable)(GL_ALPHA_TEST);
        }
        GL(Finish)();
        /* the second frame of a state asks the program that drew the first, or the variant, its last
         * form with more room and, after each, the program */
        const bool ok = count.roomy == row[k].made && count.skipped == row[k].skipped &&
                        !plain_stencil && most == (row[k].skipped ? 4 : 1);
        printf(
            "%s: %s, %s: %u of %u programs with more room, %u of %u draws skipped (%s), %u plain, "
            "%u programs asked\n",
            ok ? "ok" : "FAILED", title, row[k].what, count.roomy, row[k].made, count.skipped,
            row[k].skipped, count.skip ? count.skip : "-", plain_stencil, most);
        failed += !ok;
        first_refusal = roomy_refusal = variant_refusal = NULL;
        end(st);
    }
}
/* A draw that no program has room for takes nothing from the draws that need none: what drew before
 * it is back in its place, a program and a variant for a uniform's value alike, and is not made
 * again. The programs with more room are refused at every draw of the first six frames; the last of
 * them is still there for a draw that it does. */
static void room_in_vain(void)
{
    for (unsigned variant = 0; variant < 2; variant++) {
        struct st_context *st = begin(NULL);
        first_made = NULL;
        const GLuint name = wide_program(31, 1, variant);
        image(GL_TEXTURE0, 64, 64, false);
        GL(Finish)();
        count_reset();
        two_sided_stencil();
        first_refusal = variant ? "code size" : NULL;
        first_always = variant;
        plain_stencil = 0;
        for (unsigned frame = 0; frame < 9; frame++) {
            roomy_refusal = variant_refusal = frame < 6u ? "constants" : NULL;
            (frame % 3u == 1u ? GL(Enable) : GL(Disable))(GL_STENCIL_TEST);
            draw_value(name, 3);
            GL(Flush)();
        }
        GL(Finish)();
        const bool ok = count.roomy == 3 && count.skipped == 2 && !plain_stencil;
        printf("%s: %s, %s: %u of 3 programs with more room, %u of 2 draws skipped (%s)\n",
               ok ? "ok" : "FAILED", title, variant ? "a variant" : "a program", count.roomy,
               count.skipped, count.skip ? count.skip : "-");
        failed += !ok;
        first_refusal = roomy_refusal = variant_refusal = NULL;
        first_always = false;
        end(st);
    }
}
/* A program that keeps an if round its loops only in its form with more room: a stencil write under
 * a scissor takes the form without the if, with more room of its own, in the call that finds this
 * out. The program without room comes back for the other draws, and no trial outlives its call. */
static void guard_with_room(void)
{
    struct st_context *st = begin(NULL);
    first_made = NULL;
    const GLuint name = wide_program(31, 1, false);
    image(GL_TEXTURE0, 64, 64, false);
    GL(Finish)();
    count_reset();
    two_sided_stencil();
    roomy_guarded = true;
    plain_stencil = 0;
    bool open = false;
    const struct state *fs = NULL;
    for (unsigned frame = 0; frame < 10; frame++) {
        (frame & 1u ? GL(Enable) : GL(Disable))(GL_STENCIL_TEST);
        draw_value(name, 3);
        GL(Flush)();
        fs = context->bound[FS];
        for (unsigned i = 0; i < ROOMS; i++)
            open |= fs->u.fs.room[i].on;
    }
    const bool back = fs->u.fs.backend == first_made;
    GL(Finish)();
    const bool ok = count.roomy == 3 && !count.skipped && !plain_stencil && !open && back;
    printf("%s: %s: %u of 3 programs with more room, %u of 0 draws skipped (%s), %u plain, trials "
           "%s, the first program %s\n",
           ok ? "ok" : "FAILED", title, count.roomy, count.skipped, count.skip ? count.skip : "-",
           plain_stencil, open ? "open" : "ended", back ? "back" : "gone");
    failed += !ok;
    roomy_guarded = false;
    end(st);
}
/* Memory that is short for a moment takes no program from a draw but its own. */
static void room_without_memory(void)
{
    struct st_context *st = begin(NULL);
    const GLuint name = wide_program(31, 1, false);
    image(GL_TEXTURE0, 60, 60, false);
    GL(Finish)();
    count_reset();
    roomy_failures = 4;
    for (unsigned frame = 0; frame < 6; frame++) {
        draw_value(name, 3);
        GL(Flush)();
    }
    CHECK(!roomy_failures);
    if (count.roomy != 1) {
        printf("FAILED: %s: %u of 1 programs with more room\n", title, count.roomy);
        failed++;
    }
    expect("the fifth frame has it", 0, 0, 0, 4);
    end(st);
}

int main(void)
{
    static const GLint bounds[4] = {20, 25, 20, 26}, switches[4] = {0, 1, 0, 1},
                       values[4] = {2, 3, 2, 4};
    setvbuf(stdout, NULL, _IOLBF, 0);
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    frontend.screen = screen;
    title = "a loop's bound, a frame each";
    between_frames(loop, bounds, 3);
    title = "a read beside a per-pixel loop, a frame each";
    between_frames(read_beside, values, 3);
    title = "a condition around a read, a frame each";
    between_frames(read_if, switches, 2);
    title = "a loop's bound, two in a frame";
    between_draws(loop, 20, 25, 0);
    title = "a read beside a per-pixel loop, two in a frame";
    between_draws(read_beside, 2, 3, 1);
    /* its level is USE's, in the condition too: without a compile left the program draws */
    title = "a condition around a read, two in a frame";
    between_draws(read_if, 0, 1, 0);
    title = "a level made in USE in a condition";
    level_then_none();
    title = "three reads at one coordinate, a frame each";
    twins();
    title = "a new value and a new grouping in one draw";
    value_before_twin();
    title = "the first value of five programs in one frame";
    first_values();
    title = "a first value that draws once";
    first_value_once();
    title = "a first value that needs no variant before one that does";
    loop_after_first_value();
    title = "a first value whose variant is refused";
    first_value_refused();
    title = "a variant without memory";
    variant_without_memory();
    title = "1000 frames";
    over_frames("a new value each", chosen, 1, 0, 1, false, 1, 1, 999, 0);
    over_frames("a new value each, every other time after another draw", chosen, 1, 0, 1, true, 1,
                1, 999, 0);
    over_frames("a new value for three programs", chosen, 3, 0, 1, false, 3, 3, 2997, 0);
    over_frames("two values in turn", chosen, 1, 2, 1, false, 2, 2, 1, 0);
    over_frames("two values in turn from the draw's copy", chosen_copy, 1, 2, 1, false, 2, 2, 1, 0);
    over_frames("two bounds in turn from the draw's copy, each half of a value", bound_copy(), 1, 2,
                1, false, 2, 2, 1, 0);
    over_frames("as many values in turn as variants", chosen, 1, POULSBACK_FOLD_SLOTS, 1, false, 4,
                POULSBACK_FOLD_SLOTS, POULSBACK_FOLD_SLOTS - 1u, 0);
    /* the draws left are those of the value without a variant, and of the ones whose place a
     * refilled compile took */
    over_frames("one value more in turn than variants", chosen, 1, POULSBACK_FOLD_SLOTS + 1u, 1,
                false, 3, 31, 86, 0);
    title = "switches that are floats";
    switch_values();
    switch_sets("as many sets as variants", POULSBACK_FOLD_SLOTS, POULSBACK_FOLD_SLOTS, 0, 4);
    switch_sets("one set more", POULSBACK_FOLD_SLOTS + 1u, 16, 1, 6);
    title = "1000 frames";
    over_frames("a value for three frames", chosen, 1, 0, 3, false, 5, 31, 942, 0);
    /* at first sight, within the budget */
    over_frames("a new value each, the program refused", read_beside, 1, 0, 1, false, 16, 31, 969,
                969);
    /* each draw of the program is one job, so the budget refills no sooner */
    over_frames("a new value each, a loop that may be cut", unknown, 1, 0, 1, false, 16, 31, 969,
                0);
    title = "values that never come again before a steady one";
    decoys("one a frame", 1, false);
    decoys("eight a frame", 8, false);
    decoys("as many as leave a note free", POULSBACK_FOLD_NOTES - 2u, false);
    decoys("as many as the notes hold, the steady one in", POULSBACK_FOLD_NOTES - 1u, true);
    decoys("twice as many as notes", 2u * POULSBACK_FOLD_NOTES, true);
    among_decoys();
    among_many();
    title = "a derivative in a loop, refused at its creation";
    refused_program(slopes);
    for (unsigned k = 0; k < ARRAY_SIZE(rounded_slopes); k++) {
        title = rounded_slopes[k].title;
        refused_program(rounded_slopes[k].text);
    }
    title = "a search by pixel beside a derivative, refused at its creation";
    refused_program(sloped_search);
    title = "a search behind many float conditions beside a derivative, refused at its creation";
    refused_program(sloped_placed_search);
    title = "a search by pixel";
    searches(search);
    title = "a search behind many float conditions";
    searches(placed_search);
    title = "a program that no value saves";
    refused_for_good();
    title = "an int and a bool, refused at its creation";
    value_pairs();
    title = "a program refused at its creation, one value more than it keeps";
    one_value_more();
    title = "ten programs refused at their creation, three values each";
    shared_frame();
    title = "the refusal of a program at its link";
    refusal_named();
    title = "a variant of a refused program in a state it does not draw";
    refused_by_state();
    title = "two reasons of a refused program in turn";
    reasons_in_turn();
    title = "a refused program whose variant keeps a guard";
    guarded_variant();
    title = "a refused program in a form that is not folded";
    refused_unfolded();
    title = "a polygon stipple beside a program's textures";
    stipple_beside_textures();
    title = "what counts as a frame";
    counted();
    title = "a second context of the share group";
    second_context();
    title = "constant words";
    more_room();
    title = "values of a program that no room is enough for";
    variant_before_room();
    title = "a projector of 1 beside more room";
    projector_beside_room();
    title = "sprites and a stipple beside more room";
    forms_and_room();
    title = "a variant beside more room";
    variant_and_room();
    title = "more room in vain";
    room_in_vain();
    title = "a guard without the projector alone";
    guard_without_projector();
    title = "a guard with more room alone";
    guard_with_room();
    title = "no memory for a program with more room";
    room_without_memory();
    screen->destroy(screen);
    title = "the end";
    CHECK(!captable_held());
    return failed != 0;
}

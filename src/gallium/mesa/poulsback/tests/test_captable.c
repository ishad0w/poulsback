// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The capability table: every capability the published screen advertises is accepted.
 *
 * The screen is the product's, made on the table's kernel (test_captable_kernel.c), which grants
 * every legal request, so every refusal seen is userspace's. Its claims are read from the screen
 * itself (is_format_supported, its caps and shader caps: the ledger dump's sources), never typed
 * here: a claim added or dropped changes the cases on the next run. Each case builds the state a
 * use needs (resource, view, sampler, CSOs, a fixed shader pair for the use), draws one primitive
 * (or clears) and flushes the frame to the kernel. Its outcome:
 *   accepted    no creation returned NULL, no metrics skip or refusal, and the frame was submitted;
 *   refused     a creation returned NULL or a refusal site fired (POULSBACK_REFUSED);
 *   skipped     the context skipped the draw, clear or program, or stopped;
 * and its verdict, against tests/known-failing/ and tests/limits/ (one file per defect ID: `# `
 * lines describing the defect, then `case <glob over case ids>` lines; limits/ holds legal
 * creation refusals, GL_OUT_OF_MEMORY to the application):
 *   pass (accepted, unnamed), limit ID (a creation refusal a limits row names), known ID (refused
 *   or skipped and named by a known-failing row), FAIL (refused or skipped, unnamed), XPASS ID
 *   (accepted but named by either kind of row: delete the row) and STALE ID (a row that names no
 *   case of the section; not judged when a GLOB selects cases).
 * A section exits 1 on any FAIL, XPASS or STALE. A case id is SECTION/TARGET/FORMAT/k=v,... .
 *
 * The shader pairs are TGSI, which the context converts to NIR as it does any TGSI program:
 * fixed forms per use (an implicit-LOD read, an explicit-LOD vertex read, a shadow compare).
 *
 * usage: poulsback-captable SECTION [DIR [GLOB]]  run SECTION's cases (DIR: the tests/ directory;
 *                                                GLOB: only the cases it names)
 *        poulsback-captable --list SECTION  print SECTION's case ids and their count
 *        poulsback-captable --dump          print the ledger dump of the published screen
 *        poulsback-captable --claims FILE   compare the ledger dump with FILE (captable-claims), the
 *                                           PCI ids aside */
#include "test_captable.h"
#include "test_ledger_dump.h"
#include "poulsback_metrics.h"
#include "poulsback_public.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "tgsi/tgsi_text.h"
#include "pipe/p_shader_tokens.h"
#include "util/format/u_format.h"
#include "util/u_inlines.h"
#include "util/u_sampler.h"
#include "compiler/glsl_types.h"
#include "frontend/winsys_handle.h"
#include <unistd.h>
#include <dirent.h>
#include <math.h>
#include <fnmatch.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(2);                                                                               \
        }                                                                                          \
    } while (0)

/* ---- what the driver reported during a case ---- */
static struct {
    unsigned skips, refusals, stops;
    char why[160];
} seen;
static bool stopped; /* the context stopped: the next case begins on a new one */
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    static const char *const kinds[] = {"draw", "clear", "blit", "map", "program", "context-stop"};
    if (!seen.skips++)
        snprintf(seen.why, sizeof(seen.why), "%s: %s", kinds[what], why ? why : "no reason");
    if (what == POULSBACK_METRICS_CONTEXT_STOP)
        seen.stops++, stopped = true;
}
void __wrap_poulsback_metrics_refused(int e);
void __wrap_poulsback_metrics_refused(int e)
{
    if (!seen.refusals++ && !seen.skips)
        snprintf(seen.why, sizeof(seen.why), "refused (%d)", e);
}

/* ---- known-failing and limits rows ---- */
static struct row {
    char id[64], glob[192];
    bool limit;
    unsigned matched;
} *rows;
static unsigned row_count, row_space;

static void load_rows(const char *tests, const char *kind, bool limit)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", tests, kind);
    DIR *dir = opendir(path);
    if (!dir)
        return;
    for (struct dirent *e; (e = readdir(dir));) {
        if (e->d_name[0] == '.')
            continue;
        char file[1024], line[512];
        snprintf(file, sizeof(file), "%s/%s", path, e->d_name);
        FILE *f = fopen(file, "r");
        CHECK(f);
        while (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\n")] = 0;
            if (strncmp(line, "case ", 5))
                continue; /* the defect's description */
            if (row_count == row_space) {
                row_space = row_space ? 2 * row_space : 1024;
                rows = realloc(rows, row_space * sizeof(*rows));
                CHECK(rows);
            }
            CHECK(strlen(line + 5) < sizeof(rows->glob));
            struct row *r = &rows[row_count++];
            memset(r, 0, sizeof(*r));
            snprintf(r->id, sizeof(r->id), "%s", e->d_name);
            snprintf(r->glob, sizeof(r->glob), "%s", line + 5);
            r->limit = limit;
        }
        fclose(f);
    }
    closedir(dir);
}
static struct row *named(const char *id, bool limit)
{
    for (unsigned i = 0; i < row_count; i++)
        if (rows[i].limit == limit && !fnmatch(rows[i].glob, id, 0))
            return &rows[i];
    return NULL;
}

/* ---- the screen, its context and the fixed state ---- */
static struct pipe_screen *screen;
static struct pipe_context *ctx;
static struct pipe_resource *target;
static void *vs_plain, *fs_colour, *blend, *dsa, *raster, *elements;
static const char *section;
static bool listing;
static const char *only; /* a glob: run only the cases it names (a failing case alone, traced) */
static unsigned cases, passed, known, limits, failed, xpassed;

static void *shader(bool vertex, const char *text)
{
    if (!ctx) /* --list: no context, no program */
        return NULL;
    struct tgsi_token tokens[1024];
    CHECK(tgsi_text_translate(text, tokens, ARRAY_SIZE(tokens)));
    struct pipe_shader_state state = {.type = PIPE_SHADER_IR_TGSI, .tokens = tokens};
    return vertex ? ctx->create_vs_state(ctx, &state) : ctx->create_fs_state(ctx, &state);
}

static struct pipe_resource *resource(enum pipe_texture_target t, enum pipe_format format,
                                      unsigned w, unsigned h, unsigned d, unsigned last_level,
                                      unsigned bind)
{
    const struct pipe_resource templ = {
        .target = t,
        .format = format,
        .width0 = w,
        .height0 = h,
        .depth0 = t == PIPE_TEXTURE_3D ? d : 1,
        .array_size = t == PIPE_TEXTURE_CUBE ? 6 : 1,
        .last_level = last_level,
        .bind = bind,
    };
    return screen->resource_create(screen, &templ);
}

static unsigned context_flags;  /* L1's robust context */
static unsigned context_serial; /* a new one per context, for the programs made on it */
static void context_start(void)
{
    context_serial++;
    ctx = screen->context_create(screen, NULL, context_flags);
    CHECK(ctx);
    target = resource(PIPE_TEXTURE_2D, PIPE_FORMAT_B8G8R8A8_UNORM, 64, 64, 1, 0,
                      PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW);
    CHECK(target);
    vs_plain = shader(true, "VERT\n"
                            "DCL IN[0]\n"
                            "DCL IN[1]\n"
                            "DCL OUT[0], POSITION\n"
                            "DCL OUT[1], GENERIC[0]\n"
                            "  0: MOV OUT[0], IN[0]\n"
                            "  1: MOV OUT[1], IN[1]\n"
                            "  2: END\n");
    fs_colour = shader(false, "FRAG\n"
                              "DCL IN[0], GENERIC[0], PERSPECTIVE\n"
                              "DCL OUT[0], COLOR\n"
                              "  0: MOV OUT[0], IN[0]\n"
                              "  1: END\n");
    CHECK(vs_plain && fs_colour);
    struct pipe_blend_state b = {0};
    b.rt[0].colormask = PIPE_MASK_RGBA;
    blend = ctx->create_blend_state(ctx, &b);
    struct pipe_depth_stencil_alpha_state z = {0};
    dsa = ctx->create_depth_stencil_alpha_state(ctx, &z);
    struct pipe_rasterizer_state r = {0};
    r.half_pixel_center = true;
    r.bottom_edge_rule = true;
    r.depth_clip_near = r.depth_clip_far = true;
    r.cull_face = PIPE_FACE_NONE;
    r.fill_front = r.fill_back = PIPE_POLYGON_MODE_FILL;
    raster = ctx->create_rasterizer_state(ctx, &r);
    const struct pipe_vertex_element e[2] = {
        {.src_offset = 0, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32},
        {.src_offset = 16, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32}};
    elements = ctx->create_vertex_elements_state(ctx, 2, e);
    CHECK(blend && dsa && raster && elements);
}
static void context_end(void)
{
    ctx->delete_vs_state(ctx, vs_plain);
    ctx->delete_fs_state(ctx, fs_colour);
    ctx->delete_blend_state(ctx, blend);
    ctx->delete_depth_stencil_alpha_state(ctx, dsa);
    ctx->delete_rasterizer_state(ctx, raster);
    ctx->delete_vertex_elements_state(ctx, elements);
    pipe_resource_reference(&target, NULL);
    ctx->destroy(ctx);
    ctx = NULL;
}

/* The fixed state of a case, then its own: the colour target, viewport, CSOs and the shaders. */
static void bind(void *vs, void *fs)
{
    if (!ctx)
        return;
    struct pipe_framebuffer_state fb = {.width = 64, .height = 64, .nr_cbufs = 1};
    fb.cbufs[0] = (struct pipe_surface){.texture = target, .format = target->format};
    ctx->set_framebuffer_state(ctx, &fb);
    const struct pipe_viewport_state vp = {.scale = {32, 32, 0.5f},
                                           .translate = {32, 32, 0.5f},
                                           .swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X,
                                           .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
                                           .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z,
                                           .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W};
    ctx->set_viewport_states(ctx, 0, 1, &vp);
    ctx->bind_blend_state(ctx, blend);
    ctx->bind_depth_stencil_alpha_state(ctx, dsa);
    ctx->bind_rasterizer_state(ctx, raster);
    ctx->bind_vertex_elements_state(ctx, elements);
    ctx->bind_vs_state(ctx, vs);
    ctx->bind_fs_state(ctx, fs);
}

/* One triangle over the target, each vertex's second attribute COORD's xyz with w = W. */
static void triangle(const float coord[3][3], float w)
{
    float v[3][8] = {{-1, -1, 0, 1}, {3, -1, 0, 1}, {-1, 3, 0, 1}};
    for (unsigned i = 0; i < 3; i++)
        memcpy(&v[i][4], coord[i], sizeof(coord[i])), v[i][7] = w;
    const struct pipe_vertex_buffer vb = {.is_user_buffer = true, .buffer.user = v};
    ctx->set_vertex_buffers(ctx, 1, &vb);
    const struct pipe_draw_info info = {
        .mode = MESA_PRIM_TRIANGLES, .instance_count = 1, .max_index = 2};
    const struct pipe_draw_start_count_bias draw = {.start = 0, .count = 3};
    ctx->draw_vbo(ctx, &info, 0, NULL, &draw, 1);
}

/* ---- one case ---- */
struct outcome {
    const char *created; /* the creation that returned NULL */
};
static char case_id[256];

static void case_begin(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(case_id, sizeof(case_id), fmt, ap);
    va_end(ap);
    /* a stopped context takes no more work; the case that stopped it has released its objects */
    if (stopped && ctx) {
        context_end();
        context_start();
    }
    stopped = false;
    memset(&seen, 0, sizeof(seen));
    captable_kernel.submits = 0;
}
/* The flush and the verdict of the case begun; CREATED: a creation that returned NULL. */
static void case_end(const char *created, bool drawn)
{
    struct pipe_fence_handle *fence = NULL;
    if (!created)
        ctx->flush(ctx, &fence, 0);
    if (fence)
        screen->fence_reference(screen, &fence, NULL);
    const bool accepted =
        !created && !seen.skips && !seen.refusals && (!drawn || captable_kernel.submits);
    char why[200];
    if (created)
        snprintf(why, sizeof(why), "refused: %s returned NULL%s%s", created,
                 seen.why[0] ? ", " : "", seen.why);
    else if (!accepted)
        snprintf(why, sizeof(why), "%s", seen.why[0] ? seen.why : "skipped: nothing was submitted");
    cases++;
    struct row *k = named(case_id, false), *l = named(case_id, true);
    if (k)
        k->matched++;
    if (l)
        l->matched++;
    if (accepted && !k && !l)
        passed++;
    else if (accepted) {
        xpassed++;
        printf("captable: XPASS %s %s\n", case_id, (k ? k : l)->id);
    } else if (l && created) { /* a limit is a creation refusal, never a skipped draw */
        limits++;
    } else if (k) {
        known++;
    } else {
        failed++;
        printf("captable: FAIL %s %s\n", case_id, why);
    }
}

/* ---- textures read by a fragment or vertex shader (F1, F2, V1) ---- */
static const struct {
    enum pipe_texture_target target;
    const char *name, *tgsi;
    unsigned dims;
} targets[] = {{PIPE_TEXTURE_1D, "1d", "1D", 1},
               {PIPE_TEXTURE_2D, "2d", "2D", 2},
               {PIPE_TEXTURE_CUBE, "cube", "CUBE", 3},
               {PIPE_TEXTURE_3D, "3d", "3D", 3},
               {PIPE_TEXTURE_RECT, "rect", "RECT", 2}};
static const struct {
    const char *name;
    unsigned img, mip;
} min_filters[] = {{"N", PIPE_TEX_FILTER_NEAREST, PIPE_TEX_MIPFILTER_NONE},
                   {"L", PIPE_TEX_FILTER_LINEAR, PIPE_TEX_MIPFILTER_NONE},
                   {"NMN", PIPE_TEX_FILTER_NEAREST, PIPE_TEX_MIPFILTER_NEAREST},
                   {"LMN", PIPE_TEX_FILTER_LINEAR, PIPE_TEX_MIPFILTER_NEAREST},
                   {"NML", PIPE_TEX_FILTER_NEAREST, PIPE_TEX_MIPFILTER_LINEAR},
                   {"LML", PIPE_TEX_FILTER_LINEAR, PIPE_TEX_MIPFILTER_LINEAR}};
static const struct {
    const char *name;
    unsigned wrap;
} wraps[] = {{"REPEAT", PIPE_TEX_WRAP_REPEAT},
             {"MIRRORED_REPEAT", PIPE_TEX_WRAP_MIRROR_REPEAT},
             {"CLAMP_TO_EDGE", PIPE_TEX_WRAP_CLAMP_TO_EDGE},
             {"CLAMP_TO_BORDER", PIPE_TEX_WRAP_CLAMP_TO_BORDER},
             {"CLAMP", PIPE_TEX_WRAP_CLAMP}};

/* The PIPE_FUNC_ names, in order. */
static const char *const funcs[] = {"NEVER",   "LESS",     "EQUAL",  "LEQUAL",
                                    "GREATER", "NOTEQUAL", "GEQUAL", "ALWAYS"};

/* How a program reads its texture: the forms st emits after its lowering. */
enum read_form {
    READ_TEX,    /* implicit LOD (fragment) */
    READ_TXL,    /* explicit LOD in the coordinate's w (vertex, V1) */
    READ_TXB,    /* a shader bias in w (F3) */
    READ_TXP,    /* projective, divided by w (F3) */
    READ_SHADOW, /* a depth compare with the reference in z (F4) */
    READ_FORMS
};
static const char *const shadow_targets[] = {"SHADOW1D", "SHADOW2D", "SHADOWCUBE", NULL,
                                             "SHADOWRECT"};

/* The program of one read form and target, made once per context. */
static void *read_program(unsigned t, enum read_form form)
{
    static void *made[READ_FORMS][ARRAY_SIZE(targets)];
    static unsigned made_for;
    if (made_for != context_serial)
        memset(made, 0, sizeof(made)), made_for = context_serial;
    if (made[form][t])
        return made[form][t];
    static const char *const ops[READ_FORMS] = {"TEX", "TXL", "TXB", "TXP", "TEX"};
    const char *tgsi = form == READ_SHADOW ? shadow_targets[t] : targets[t].tgsi;
    char text[512];
    if (!tgsi)
        return NULL;
    if (form == READ_TXL)
        snprintf(text, sizeof(text),
                 "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\nDCL OUT[1], GENERIC[0]\n"
                 "DCL SAMP[0]\nDCL SVIEW[0], %s, FLOAT\n"
                 "  0: MOV OUT[0], IN[0]\n  1: TXL OUT[1], IN[1], SAMP[0], %s\n  2: END\n",
                 targets[t].tgsi, tgsi);
    else
        snprintf(text, sizeof(text),
                 "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\n"
                 "DCL SAMP[0]\nDCL SVIEW[0], %s, FLOAT\n"
                 "  0: %s OUT[0], IN[0], SAMP[0], %s\n  1: END\n",
                 tgsi, ops[form], tgsi);
    return made[form][t] = shader(form == READ_TXL, text);
}

static unsigned levels_of(unsigned w, unsigned h, unsigned d)
{
    unsigned m = MAX2(MAX2(w, h), d), n = 1;
    while (m >>= 1)
        n++;
    return n;
}

/* One use of a sampled texture: the resource, its view, sampler and read. */
struct texture_use {
    unsigned t;
    enum pipe_format format;
    unsigned w, h, d;
    bool chain;
    unsigned min, mag, wrap[3]; /* indices into min_filters and wraps */
    enum read_form form;
    float w_value;                /* the coordinate's w: TXL's LOD, TXB's bias, TXP's divisor */
    float lod_bias;               /* the sampler's */
    float min_lod, max_lod;       /* max_lod < 0: GL's default, 1000 */
    int first_level, last_level;  /* the view's; first_level < 0: the whole chain */
    const unsigned char *swizzle; /* the view's, NULL: identity */
    bool border;                  /* a non-zero border colour */
    int compare;                  /* a PIPE_FUNC_ with compare_mode R_TO_TEXTURE, or -1 */
    char extra[96];               /* the case id's tail past the F1 keys */
};

static void size_name(char *out, size_t n, unsigned t, unsigned w, unsigned h, unsigned d)
{
    if (targets[t].target == PIPE_TEXTURE_3D)
        snprintf(out, n, "%ux%ux%u", w, h, d);
    else if (targets[t].target == PIPE_TEXTURE_2D || targets[t].target == PIPE_TEXTURE_RECT)
        snprintf(out, n, "%ux%u", w, h);
    else
        snprintf(out, n, "%u", w);
}

static void texture_case(const struct texture_use *u)
{
    const unsigned t = u->t;
    char size[32];
    size_name(size, sizeof(size), t, u->w, u->h, u->d);
    char wrap[64];
    if (u->wrap[0] == u->wrap[1] && u->wrap[1] == u->wrap[2])
        snprintf(wrap, sizeof(wrap), "%s", wraps[u->wrap[0]].name);
    else
        snprintf(wrap, sizeof(wrap), "%s/%s/%s", wraps[u->wrap[0]].name, wraps[u->wrap[1]].name,
                 wraps[u->wrap[2]].name);
    case_begin("%s/%s/%s/size=%s,levels=%s,min=%s,mag=%s,wrap=%s%s", section, targets[t].name,
               util_format_short_name(u->format), size, u->chain ? "chain" : "1",
               min_filters[u->min].name, u->mag ? "L" : "N", wrap, u->extra);
    if (only && fnmatch(only, case_id, 0))
        return;
    if (listing) {
        printf("%s\n", case_id);
        cases++;
        return;
    }
    const unsigned last = u->chain ? levels_of(u->w, u->h, u->d) - 1 : 0;
    struct pipe_resource *tex =
        resource(targets[t].target, u->format, u->w, u->h, u->d, last, PIPE_BIND_SAMPLER_VIEW);
    if (!tex)
        return case_end("resource_create", true);
    struct pipe_sampler_view templ, *view;
    u_sampler_view_default_template(&templ, tex, u->format);
    if (u->first_level >= 0)
        templ.u.tex.first_level = (unsigned)u->first_level,
        templ.u.tex.last_level = (unsigned)u->last_level;
    if (u->swizzle)
        templ.swizzle_r = u->swizzle[0], templ.swizzle_g = u->swizzle[1],
        templ.swizzle_b = u->swizzle[2], templ.swizzle_a = u->swizzle[3];
    view = ctx->create_sampler_view(ctx, tex, &templ);
    struct pipe_sampler_state s = {0};
    s.wrap_s = wraps[u->wrap[0]].wrap, s.wrap_t = wraps[u->wrap[1]].wrap;
    s.wrap_r = wraps[u->wrap[2]].wrap;
    s.min_img_filter = min_filters[u->min].img;
    s.min_mip_filter = min_filters[u->min].mip;
    s.mag_img_filter = u->mag ? PIPE_TEX_FILTER_LINEAR : PIPE_TEX_FILTER_NEAREST;
    /* as st_convert_sampler makes it for this screen: unnormalized rect coordinates only with
     * texrect (without, the state tracker lowers them), seamless cubes only when claimed */
    s.unnormalized_coords = targets[t].target == PIPE_TEXTURE_RECT && screen->caps.texrect;
    s.lod_bias = u->lod_bias;
    s.min_lod = u->min_lod;
    s.max_lod = u->max_lod < 0 ? 1000.0f : u->max_lod;
    s.seamless_cube_map = screen->caps.seamless_cube_map;
    if (u->border)
        s.border_color.f[0] = 0.25f, s.border_color.f[1] = 0.5f, s.border_color.f[2] = 0.75f,
        s.border_color.f[3] = 1.0f;
    if (u->compare >= 0)
        s.compare_mode = PIPE_TEX_COMPARE_R_TO_TEXTURE, s.compare_func = (unsigned)u->compare;
    void *sampler = view ? ctx->create_sampler_state(ctx, &s) : NULL;
    void *program = sampler ? read_program(t, u->form) : NULL;
    const bool vertex = u->form == READ_TXL;
    if (!program) {
        const char *what = !view      ? "create_sampler_view"
                           : !sampler ? "create_sampler_state"
                           : vertex   ? "create_vs_state"
                                      : "create_fs_state";
        if (sampler)
            ctx->delete_sampler_state(ctx, sampler);
        if (view)
            ctx->sampler_view_release(ctx, view);
        pipe_resource_reference(&tex, NULL);
        return case_end(what, true);
    }
    const mesa_shader_stage stage = vertex ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
    bind(vertex ? program : vs_plain, vertex ? fs_colour : program);
    ctx->set_sampler_views(ctx, stage, 0, 1, 0, &view);
    ctx->bind_sampler_states(ctx, stage, 0, 1, &sampler);
    const float n = targets[t].target == PIPE_TEXTURE_RECT ? (float)u->w : 1.0f;
    const float coord[3][3] = {{0, 0, 0.5f}, {2 * n, 0, 0.5f}, {0, 2 * n, 0.5f}};
    triangle(coord, u->w_value);
    case_end(NULL, true);
    ctx->set_sampler_views(ctx, stage, 0, 0, 1, NULL);
    ctx->bind_sampler_states(ctx, stage, 0, 1, (void *[]){NULL});
    ctx->delete_sampler_state(ctx, sampler);
    ctx->sampler_view_release(ctx, view);
    pipe_resource_reference(&tex, NULL);
}

/* A use with F1's defaults: TARGET's FORMAT at size Z, an implicit-LOD read. */
static struct texture_use base_use(unsigned t, unsigned f, const unsigned size[3], bool chain,
                                   unsigned min, unsigned mag, unsigned wrap)
{
    return (struct texture_use){.t = t,
                                .format = (enum pipe_format)f,
                                .w = size[0],
                                .h = size[1],
                                .d = size[2],
                                .chain = chain,
                                .min = min,
                                .mag = mag,
                                .wrap = {wrap, wrap, wrap},
                                .form = READ_TEX,
                                .w_value = 1.0f,
                                .max_lod = -1.0f,
                                .first_level = -1,
                                .compare = -1};
}

/* Whether GL can make a texture of FORMAT on target T: block-compressed images are 2D or cube
 * faces only (CompressedTexImage1D/3D and rectangles refuse S3TC/RGTC), and the state tracker
 * reads integer formats with nearest filters only, which no claimed format needs here. */
static bool gl_texture(unsigned t, unsigned f)
{
    const struct util_format_description *d = util_format_description((enum pipe_format)f);
    if (util_format_is_compressed((enum pipe_format)f))
        return targets[t].target == PIPE_TEXTURE_2D || targets[t].target == PIPE_TEXTURE_CUBE;
    return !util_format_is_pure_integer((enum pipe_format)f) || d->nr_channels == 0;
}

/* The sizes a sampled target is read at: a power of two and not (rect: not only). */
static const unsigned sample_sizes[][2][3] = {{{64, 1, 1}, {63, 1, 1}},   /* 1D */
                                              {{64, 64, 1}, {63, 17, 1}}, /* 2D */
                                              {{64, 64, 1}, {63, 63, 1}}, /* cube */
                                              {{16, 16, 16}, {15, 9, 5}}, /* 3D */
                                              {{63, 17, 1}, {0, 0, 0}}};  /* rect */

/* The colour claims of a sampled target: every format the screen takes as its sampler view. */
static bool colour_claim(unsigned t, unsigned f)
{
    return screen->is_format_supported(screen, (enum pipe_format)f, targets[t].target, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW) &&
           !util_format_is_depth_or_stencil((enum pipe_format)f) && gl_texture(t, f);
}

/* F1, F2 and V1: every colour claim at both sizes, levels, filters and wraps; V1 under LOD clamps
 * too. */
static void sampled(unsigned t, bool vertex)
{
    const bool rect = targets[t].target == PIPE_TEXTURE_RECT;
    const int lods[] = {0, 15};
    for (unsigned f = 1; f < PIPE_FORMAT_COUNT; f++) {
        if (!colour_claim(t, f))
            continue;
        for (unsigned z = 0; z < 2 && sample_sizes[t][z][0]; z++)
            for (unsigned chain = 0; chain < (rect ? 1u : 2u); chain++)
                for (unsigned min = 0; min < (rect ? 2u : ARRAY_SIZE(min_filters)); min++)
                    for (unsigned mag = 0; mag < 2; mag++)
                        for (unsigned wrap = rect ? 2 : 0; wrap < ARRAY_SIZE(wraps); wrap++)
                            for (unsigned l = 0; l < (vertex && !rect ? 2u : 1u); l++) {
                                struct texture_use u =
                                    base_use(t, f, sample_sizes[t][z], chain, min, mag, wrap);
                                if (vertex) {
                                    u.form = READ_TXL, u.w_value = (float)lods[l] / 10.0f;
                                    snprintf(u.extra, sizeof(u.extra), ",lod=%d.%d", lods[l] / 10,
                                             lods[l] % 10);
                                }
                                texture_case(&u);
                            }
        /* the mip filters under LOD clamps that leave one level: inside the chain, past it */
        for (unsigned z = 0; vertex && !rect && z < 2; z++)
            for (unsigned min = 2; min < ARRAY_SIZE(min_filters); min++)
                for (unsigned mag = 0; mag < 2; mag++)
                    for (unsigned l = 0; l < 2; l++) {
                        struct texture_use u =
                            base_use(t, f, sample_sizes[t][z], true, min, mag, 2);
                        u.form = READ_TXL, u.w_value = 1.5f;
                        u.min_lod = l ? 50.0f : 2.0f, u.max_lod = l ? 1000.0f : 2.0f;
                        snprintf(u.extra, sizeof(u.extra), ",lod=1.5,min-lod=%g,max-lod=%g",
                                 u.min_lod, u.max_lod);
                        texture_case(&u);
                    }
    }
}

/* F3: the sampler and view add-ons on each colour claim's base case (the chain read LML/L under
 * REPEAT; a rectangle: one level, L/L under CLAMP_TO_EDGE), at both sizes. */
static void sampled_addons(unsigned t)
{
    static const unsigned char abgr[4] = {PIPE_SWIZZLE_W, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_Y,
                                          PIPE_SWIZZLE_X},
                               mixed[4] = {PIPE_SWIZZLE_0, PIPE_SWIZZLE_1, PIPE_SWIZZLE_X,
                                           PIPE_SWIZZLE_Y};
    const bool rect = targets[t].target == PIPE_TEXTURE_RECT;
    const float bias = screen->caps.max_texture_lod_bias;
    for (unsigned f = 1; f < PIPE_FORMAT_COUNT; f++) {
        if (!colour_claim(t, f))
            continue;
        for (unsigned z = 0; z < 2 && sample_sizes[t][z][0]; z++) {
            const struct texture_use b = rect ? base_use(t, f, sample_sizes[t][z], false, 1, 1, 2)
                                              : base_use(t, f, sample_sizes[t][z], true, 5, 1, 0);
            const unsigned levels = rect ? 1 : levels_of(b.w, b.h, b.d);
            struct texture_use u[10];
            unsigned n = 0;
            if (!rect) {
                u[n] = b, u[n].lod_bias = -bias;
                snprintf(u[n++].extra, sizeof(b.extra), ",lod-bias=-%.3f", bias);
                u[n] = b, u[n].lod_bias = bias;
                snprintf(u[n++].extra, sizeof(b.extra), ",lod-bias=%.3f", bias);
                u[n] = b, u[n].form = READ_TXB, u[n].w_value = 1.5f;
                snprintf(u[n++].extra, sizeof(b.extra), ",shader-bias=1.5");
                u[n] = b, u[n].min_lod = 0.5f, u[n].max_lod = 2.5f;
                snprintf(u[n++].extra, sizeof(b.extra), ",min-lod=0.5,max-lod=2.5");
                if (levels > 2) {
                    u[n] = b, u[n].first_level = 1, u[n].last_level = 2;
                    snprintf(u[n++].extra, sizeof(b.extra), ",base-level=1,max-level=2");
                }
                u[n] = b, u[n].wrap[1] = 2, u[n].wrap[2] = 1; /* S REPEAT, T EDGE, R MIRRORED */
                snprintf(u[n++].extra, sizeof(b.extra), ",mixed-wraps");
            } else {
                u[n] = b, u[n].wrap[1] = 3; /* S CLAMP_TO_EDGE, T CLAMP_TO_BORDER */
                snprintf(u[n++].extra, sizeof(b.extra), ",mixed-wraps");
            }
            u[n] = b, u[n].swizzle = abgr;
            snprintf(u[n++].extra, sizeof(b.extra), ",swizzle=ABGR");
            u[n] = b, u[n].swizzle = mixed;
            snprintf(u[n++].extra, sizeof(b.extra), ",swizzle=01RG");
            u[n] = b, u[n].wrap[0] = u[n].wrap[1] = u[n].wrap[2] = 3, u[n].border = true;
            snprintf(u[n++].extra, sizeof(b.extra), ",border=nonzero");
            u[n] = b, u[n].form = READ_TXP, u[n].w_value = 2.0f;
            snprintf(u[n++].extra, sizeof(b.extra), ",proj");
            for (unsigned i = 0; i < n; i++)
                texture_case(&u[i]);
        }
    }
}

/* F4: every depth claim read by a shadow compare, each function, filters and sizes; the wraps
 * with a border, compared and not; then the depth texture modes, which st makes view swizzles, on
 * the plain LEQUAL read. */
static void shadowed(unsigned t)
{
    static const struct {
        const char *name;
        unsigned char swizzle[4];
    } modes[] = {{"LUMINANCE", {PIPE_SWIZZLE_X, PIPE_SWIZZLE_X, PIPE_SWIZZLE_X, PIPE_SWIZZLE_1}},
                 {"INTENSITY", {PIPE_SWIZZLE_X, PIPE_SWIZZLE_X, PIPE_SWIZZLE_X, PIPE_SWIZZLE_X}},
                 {"ALPHA", {PIPE_SWIZZLE_0, PIPE_SWIZZLE_0, PIPE_SWIZZLE_0, PIPE_SWIZZLE_X}}};
    static const unsigned mins[] = {0, 1, 5}; /* N, L, LML */
    const bool rect = targets[t].target == PIPE_TEXTURE_RECT;
    if (!shadow_targets[t])
        return;
    for (unsigned f = 1; f < PIPE_FORMAT_COUNT; f++) {
        if (!util_format_is_depth_or_stencil((enum pipe_format)f) ||
            !util_format_has_depth(util_format_description((enum pipe_format)f)) ||
            !screen->is_format_supported(screen, (enum pipe_format)f, targets[t].target, 0, 0,
                                         PIPE_BIND_SAMPLER_VIEW))
            continue;
        for (unsigned z = 0; z < 2 && sample_sizes[t][z][0]; z++) {
            for (unsigned func = 0; func < ARRAY_SIZE(funcs); func++)
                for (unsigned m = 0; m < (rect ? 2u : ARRAY_SIZE(mins)); m++)
                    for (unsigned mag = 0; mag < 2; mag++) {
                        struct texture_use u =
                            base_use(t, f, sample_sizes[t][z], mins[m] > 1, mins[m], mag, 2);
                        u.form = READ_SHADOW, u.compare = (int)func;
                        snprintf(u.extra, sizeof(u.extra), ",compare=%s", funcs[func]);
                        texture_case(&u);
                    }
            /* the wraps that take the border, compared and not */
            for (unsigned m = 0; m < (rect ? 2u : ARRAY_SIZE(mins)); m++)
                for (unsigned k = 0; k < 8; k++) {
                    struct texture_use u = base_use(t, f, sample_sizes[t][z], mins[m] > 1, mins[m],
                                                    k & 1u, k & 2u ? 4 : 3);
                    if (k & 4u)
                        u.form = READ_SHADOW, u.compare = PIPE_FUNC_LEQUAL;
                    snprintf(u.extra, sizeof(u.extra), ",compare=%s", k & 4u ? "LEQUAL" : "NONE");
                    texture_case(&u);
                }
            for (unsigned m = 0; m < ARRAY_SIZE(modes); m++) {
                struct texture_use u = base_use(t, f, sample_sizes[t][z], false, 0, 0, 2);
                u.form = READ_SHADOW, u.compare = PIPE_FUNC_LEQUAL, u.swizzle = modes[m].swizzle;
                snprintf(u.extra, sizeof(u.extra), ",compare=LEQUAL,depth-mode=%s", modes[m].name);
                texture_case(&u);
            }
        }
    }
}

/* ---- render targets and depth-stencil targets (R1 x R2, Z1) ---- */

/* One operation on a framebuffer: a clear, or a draw under its own blend, depth-stencil-alpha
 * and rasterizer state, with a depth attachment of its own (R2's depth rows). */
struct render_op {
    char name[48];
    enum { OP_CLEAR, OP_DRAW } kind;
    unsigned clear; /* PIPE_CLEAR_ bits */
    bool scissored;
    struct pipe_blend_state blend; /* rt[0].colormask 0 with no blend: the default */
    bool blend_set, blend_colour;
    struct pipe_depth_stencil_alpha_state dsa;
    bool offset;         /* polygon offset fill */
    enum pipe_format zs; /* R2: a depth attachment of this format */
    unsigned zs_scale;   /* R2: 1, or 2 for one larger than the colour target */
};

/* A framebuffer: TARGET's COLOUR (PIPE_FORMAT_NONE: none) at W x H x D, its LEVEL and LAYER, and a
 * depth-stencil attachment ZS (PIPE_FORMAT_NONE: none) of target ZS_TARGET at ZW x ZH. */
struct fb_use {
    unsigned t;
    enum pipe_format colour, zs;
    enum pipe_texture_target zs_target;
    unsigned w, h, d, level, layer, zw, zh;
};

static void render_case(const struct fb_use *u, const struct render_op *op)
{
    char size[32];
    snprintf(size, sizeof(size),
             u->d > 1   ? "%ux%ux%u"
             : u->h > 1 ? "%ux%u"
                        : "%u",
             u->w, u->h, u->d);
    const bool colour = u->colour != PIPE_FORMAT_NONE;
    const unsigned last = u->level ? levels_of(u->w, u->h, u->d) - 1 : 0;
    const unsigned lw = u_minify(u->w, last), lh = u_minify(u->h, last);
    if (op->zs_scale > 1 && MAX2(lw, lh) * op->zs_scale > screen->caps.max_texture_2d_size)
        return; /* no renderbuffer GL can make: the larger attachment is past the 2D limit */
    if (colour)
        case_begin("%s/%s/%s/size=%s,level=%u,layer=%u,op=%s", section, targets[u->t].name,
                   util_format_short_name(u->colour), size, u->level, u->layer, op->name);
    else
        case_begin("%s/%s/%s/size=%s,op=%s", section, targets[u->t].name,
                   util_format_short_name(u->zs), size, op->name);
    if (only && fnmatch(only, case_id, 0))
        return;
    if (listing) {
        printf("%s\n", case_id);
        cases++;
        return;
    }
    struct pipe_resource *rt = NULL, *zs = NULL;
    const enum pipe_format zs_format = op->zs != PIPE_FORMAT_NONE ? op->zs : u->zs;
    if (colour && !(rt = resource(targets[u->t].target, u->colour, u->w, u->h, u->d, last,
                                  PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW)))
        return case_end("resource_create", true);
    if (zs_format != PIPE_FORMAT_NONE) {
        const unsigned scale = op->zs_scale ? op->zs_scale : 1;
        zs = op->zs != PIPE_FORMAT_NONE
                 ? resource(PIPE_TEXTURE_2D, zs_format, lw * scale, lh * scale, 1, 0,
                            PIPE_BIND_DEPTH_STENCIL) /* a renderbuffer */
                 : resource(u->zs_target, zs_format, u->zw, u->zh, 1, 0,
                            PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW);
        if (!zs) {
            pipe_resource_reference(&rt, NULL);
            return case_end("resource_create", true);
        }
    }
    void *b = op->blend_set ? ctx->create_blend_state(ctx, &op->blend) : NULL;
    void *z = ctx->create_depth_stencil_alpha_state(ctx, &op->dsa);
    struct pipe_rasterizer_state rs = {0};
    rs.half_pixel_center = rs.bottom_edge_rule = true;
    rs.depth_clip_near = rs.depth_clip_far = true;
    rs.fill_front = rs.fill_back = PIPE_POLYGON_MODE_FILL;
    rs.offset_tri = op->offset, rs.offset_units = 2.0f, rs.offset_scale = 1.0f;
    void *r = ctx->create_rasterizer_state(ctx, &rs);
    if ((op->blend_set && !b) || !z || !r) {
        if (b)
            ctx->delete_blend_state(ctx, b);
        if (z)
            ctx->delete_depth_stencil_alpha_state(ctx, z);
        if (r)
            ctx->delete_rasterizer_state(ctx, r);
        pipe_resource_reference(&rt, NULL);
        pipe_resource_reference(&zs, NULL);
        return case_end(!z   ? "create_depth_stencil_alpha_state"
                        : !r ? "create_rasterizer_state"
                             : "create_blend_state",
                        true);
    }
    bind(vs_plain, fs_colour);
    if (b)
        ctx->bind_blend_state(ctx, b);
    ctx->bind_depth_stencil_alpha_state(ctx, z);
    ctx->bind_rasterizer_state(ctx, r);
    if (op->blend_colour)
        ctx->set_blend_color(ctx, &(struct pipe_blend_color){{0.25f, 0.5f, 0.75f, 0.5f}});
    if (op->dsa.stencil[0].enabled)
        ctx->set_stencil_ref(ctx, (struct pipe_stencil_ref){{0x80, 0x40}});
    const unsigned fw = colour ? lw : u->zw, fh = colour ? lh : u->zh;
    struct pipe_framebuffer_state fb = {.width = fw, .height = fh, .nr_cbufs = colour};
    if (colour)
        fb.cbufs[0] = (struct pipe_surface){.texture = rt,
                                            .format = u->colour,
                                            .level = last,
                                            .first_layer = u->layer,
                                            .last_layer = u->layer};
    if (zs)
        fb.zsbuf = (struct pipe_surface){.texture = zs, .format = zs_format};
    ctx->set_framebuffer_state(ctx, &fb);
    const union pipe_color_union value = {.f = {0.25f, 0.5f, 0.75f, 1.0f}};
    if (op->kind == OP_CLEAR) {
        const struct pipe_scissor_state box = {0, 0, MAX2(fw / 2, 1), MAX2(fh / 2, 1)};
        ctx->clear(ctx, op->clear, PIPE_MASK_RGBA, 0xff, op->scissored ? &box : NULL, &value, 1.0,
                   0x40);
    } else {
        const float coord[3][3] = {{0.5f, 0.25f, 1}, {0.5f, 0.25f, 1}, {0.5f, 0.25f, 1}};
        triangle(coord, 1.0f);
    }
    case_end(NULL, true);
    struct pipe_framebuffer_state none = {0};
    ctx->set_framebuffer_state(ctx, &none);
    ctx->bind_blend_state(ctx, blend);
    ctx->bind_depth_stencil_alpha_state(ctx, dsa);
    ctx->bind_rasterizer_state(ctx, raster);
    if (b)
        ctx->delete_blend_state(ctx, b);
    ctx->delete_depth_stencil_alpha_state(ctx, z);
    ctx->delete_rasterizer_state(ctx, r);
    pipe_resource_reference(&rt, NULL);
    pipe_resource_reference(&zs, NULL);
}

#define OPS 96
static struct render_op ops[OPS];
static unsigned op_count;
static struct render_op *op_add(const char *fmt, ...)
{
    CHECK(op_count < OPS);
    struct render_op *op = &ops[op_count++];
    memset(op, 0, sizeof(*op));
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(op->name, sizeof(op->name), fmt, ap);
    va_end(ap);
    op->kind = OP_DRAW;
    return op;
}
static struct render_op *blend_add(const char *fmt, const char *value, unsigned func, unsigned src,
                                   unsigned dst)
{
    struct render_op *op = op_add(fmt, value);
    op->blend_set = true;
    op->blend.rt[0] = (struct pipe_rt_blend_state){.blend_enable = 1,
                                                   .rgb_func = func,
                                                   .rgb_src_factor = src,
                                                   .rgb_dst_factor = dst,
                                                   .alpha_func = func,
                                                   .alpha_src_factor = src,
                                                   .alpha_dst_factor = dst,
                                                   .colormask = PIPE_MASK_RGBA};
    return op;
}

/* R1's three operations and R2's states on them: blend equations and factors, separate and
 * constant blending, colour masks, dither, alpha test, and a depth attachment of each claimed
 * depth format at the target's size and (mixed_framebuffer_sizes) larger. */
static void colour_ops(void)
{
    static const struct {
        const char *name;
        unsigned factor;
    } factors[] = {{"ONE", PIPE_BLENDFACTOR_ONE},
                   {"SRC_COLOR", PIPE_BLENDFACTOR_SRC_COLOR},
                   {"SRC_ALPHA", PIPE_BLENDFACTOR_SRC_ALPHA},
                   {"DST_ALPHA", PIPE_BLENDFACTOR_DST_ALPHA},
                   {"DST_COLOR", PIPE_BLENDFACTOR_DST_COLOR},
                   {"CONST_COLOR", PIPE_BLENDFACTOR_CONST_COLOR},
                   {"CONST_ALPHA", PIPE_BLENDFACTOR_CONST_ALPHA},
                   {"ZERO", PIPE_BLENDFACTOR_ZERO},
                   {"INV_SRC_COLOR", PIPE_BLENDFACTOR_INV_SRC_COLOR},
                   {"INV_SRC_ALPHA", PIPE_BLENDFACTOR_INV_SRC_ALPHA},
                   {"INV_DST_ALPHA", PIPE_BLENDFACTOR_INV_DST_ALPHA},
                   {"INV_DST_COLOR", PIPE_BLENDFACTOR_INV_DST_COLOR},
                   {"INV_CONST_COLOR", PIPE_BLENDFACTOR_INV_CONST_COLOR},
                   {"INV_CONST_ALPHA", PIPE_BLENDFACTOR_INV_CONST_ALPHA},
                   {"SRC_ALPHA_SATURATE", PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE}};
    static const struct {
        const char *name;
        unsigned func;
    } equations[] = {{"ADD", PIPE_BLEND_ADD},
                     {"SUBTRACT", PIPE_BLEND_SUBTRACT},
                     {"REVERSE_SUBTRACT", PIPE_BLEND_REVERSE_SUBTRACT},
                     {"MIN", PIPE_BLEND_MIN},
                     {"MAX", PIPE_BLEND_MAX}};
    static const struct {
        const char *name;
        enum pipe_format format;
    } depths[] = {{"Z16", PIPE_FORMAT_Z16_UNORM},
                  {"Z24X8", PIPE_FORMAT_Z24X8_UNORM},
                  {"Z24S8", PIPE_FORMAT_Z24_UNORM_S8_UINT}};
    op_count = 0;
    op_add("clear")->kind = OP_CLEAR, ops[op_count - 1].clear = PIPE_CLEAR_COLOR0;
    struct render_op *op = op_add("clear-scissored");
    op->kind = OP_CLEAR, op->clear = PIPE_CLEAR_COLOR0, op->scissored = true;
    op_add("draw");
    for (unsigned i = 0; i < ARRAY_SIZE(equations); i++)
        blend_add("blend-eq=%s", equations[i].name, equations[i].func, PIPE_BLENDFACTOR_SRC_ALPHA,
                  PIPE_BLENDFACTOR_INV_SRC_ALPHA);
    for (unsigned i = 0; i < ARRAY_SIZE(factors); i++)
        blend_add("blend-src=%s", factors[i].name, PIPE_BLEND_ADD, factors[i].factor,
                  PIPE_BLENDFACTOR_INV_SRC_ALPHA)
            ->blend_colour = true;
    for (unsigned i = 0; i + 1 < ARRAY_SIZE(factors); i++) /* SRC_ALPHA_SATURATE: source only */
        blend_add("blend-dst=%s", factors[i].name, PIPE_BLEND_ADD, PIPE_BLENDFACTOR_SRC_ALPHA,
                  factors[i].factor)
            ->blend_colour = true;
    op = blend_add("blend-separate%s", "", PIPE_BLEND_ADD, PIPE_BLENDFACTOR_SRC_ALPHA,
                   PIPE_BLENDFACTOR_INV_SRC_ALPHA);
    op->blend.rt[0].alpha_src_factor = PIPE_BLENDFACTOR_ONE;
    op->blend.rt[0].alpha_dst_factor = PIPE_BLENDFACTOR_ZERO;
    op->blend.rt[0].alpha_func = PIPE_BLEND_MAX;
    blend_add("blend-constant%s", "", PIPE_BLEND_ADD, PIPE_BLENDFACTOR_CONST_COLOR,
              PIPE_BLENDFACTOR_INV_CONST_COLOR)
        ->blend_colour = true;
    static const struct {
        const char *name;
        unsigned mask;
    } masks[] = {{"R", PIPE_MASK_R}, {"A", PIPE_MASK_A}, {"none", 0}};
    for (unsigned i = 0; i < ARRAY_SIZE(masks); i++) {
        op = op_add("colormask=%s", masks[i].name);
        op->blend_set = true, op->blend.rt[0].colormask = masks[i].mask;
    }
    op = op_add("dither");
    op->blend_set = true, op->blend.dither = true, op->blend.rt[0].colormask = PIPE_MASK_RGBA;
    for (unsigned i = 0; i < ARRAY_SIZE(funcs); i++) {
        op = op_add("alpha-test=%s", funcs[i]);
        op->dsa.alpha_enabled = 1, op->dsa.alpha_func = i, op->dsa.alpha_ref_value = 0.5f;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(depths); i++)
        for (unsigned scale = 1; scale <= (screen->caps.mixed_framebuffer_sizes ? 2u : 1u);
             scale++) {
            if (!screen->is_format_supported(screen, depths[i].format, PIPE_TEXTURE_2D, 0, 0,
                                             PIPE_BIND_DEPTH_STENCIL))
                continue;
            op = op_add("depth=%s%s", depths[i].name, scale > 1 ? ",larger" : "");
            op->zs = depths[i].format, op->zs_scale = scale;
            op->dsa.depth_enabled = 1, op->dsa.depth_writemask = 1;
            op->dsa.depth_func = PIPE_FUNC_LESS;
        }
}

static const unsigned render_sizes[][4][3] = {
    {{64, 1, 1}, {63, 1, 1}, {2048, 1, 1}, {0}},               /* 1D */
    {{64, 64, 1}, {63, 17, 1}, {2048, 2048, 1}, {2048, 1, 1}}, /* 2D */
    {{64, 64, 1}, {63, 63, 1}, {512, 512, 1}, {0}},            /* cube */
    {{16, 16, 16}, {15, 9, 5}, {0}, {0}},                      /* 3D */
    {{63, 17, 1}, {2048, 2048, 1}, {0}, {0}}};                 /* rect */

/* R1-x R2: every colour claim of target T at its sizes, levels and faces or slices, each op. */
static void rendered(unsigned t, bool states)
{
    colour_ops();
    const unsigned n = states ? op_count : 3; /* R1: clear, clear-scissored, draw */
    for (unsigned f = 1; f < PIPE_FORMAT_COUNT; f++) {
        if (!screen->is_format_supported(screen, (enum pipe_format)f, targets[t].target, 0, 0,
                                         PIPE_BIND_RENDER_TARGET))
            continue;
        for (unsigned z = 0; z < 4 && render_sizes[t][z][0]; z++) {
            const unsigned w = render_sizes[t][z][0], h = render_sizes[t][z][1],
                           d = render_sizes[t][z][2];
            const bool levels =
                targets[t].target != PIPE_TEXTURE_RECT && targets[t].target != PIPE_TEXTURE_3D;
            const unsigned faces = targets[t].target == PIPE_TEXTURE_CUBE ? 6 : 1;
            for (unsigned level = 0; level < (levels ? 2u : 1u); level++)
                for (unsigned layer = 0; layer < faces; layer++)
                    for (unsigned o = states ? 3 : 0; o < n; o++) {
                        struct fb_use u = {.t = t,
                                           .colour = (enum pipe_format)f,
                                           .zs = PIPE_FORMAT_NONE,
                                           .w = w,
                                           .h = h,
                                           .d = d,
                                           .level = level,
                                           .layer = layer};
                        if (targets[t].target == PIPE_TEXTURE_3D) {
                            /* slices: the first and last of the POT box, the middle of the NPOT */
                            const unsigned slices[2] = {z ? d / 2 : 0, z ? d / 2 : d - 1};
                            for (unsigned s = 0; s < (z ? 1u : 2u); s++)
                                u.layer = slices[s], render_case(&u, &ops[o]);
                        } else {
                            render_case(&u, &ops[o]);
                        }
                    }
        }
    }
}

/* Z1: every depth-stencil claim of target T at R1's sizes for it: depth functions with writes on
 * and off; with stencil, each function and each operation on fail, zfail and zpass, two-sided;
 * polygon offset; depth, stencil and scissored clears. The colour target is BGRA8 of the same
 * target and size where that is claimed. */
static void depth_targets(unsigned t)
{
    static const char *const stencil_ops[] = {"KEEP", "ZERO",      "REPLACE",   "INCR",
                                              "DECR", "INCR_WRAP", "DECR_WRAP", "INVERT"};
    for (unsigned f = 1; f < PIPE_FORMAT_COUNT; f++) {
        const enum pipe_format format = (enum pipe_format)f;
        if (!util_format_is_depth_or_stencil(format) ||
            !screen->is_format_supported(screen, format, targets[t].target, 0, 0,
                                         PIPE_BIND_DEPTH_STENCIL))
            continue;
        const bool stencil = util_format_has_stencil(util_format_description(format));
        const enum pipe_format colour =
            screen->is_format_supported(screen, PIPE_FORMAT_B8G8R8A8_UNORM, targets[t].target, 0, 0,
                                        PIPE_BIND_RENDER_TARGET)
                ? PIPE_FORMAT_B8G8R8A8_UNORM
                : PIPE_FORMAT_NONE;
        op_count = 0;
        for (unsigned i = 0; i < ARRAY_SIZE(funcs); i++)
            for (unsigned write = 0; write < 2; write++) {
                struct render_op *op =
                    op_add("depth-func=%s,write=%s", funcs[i], write ? "on" : "off");
                op->dsa.depth_enabled = 1, op->dsa.depth_func = i, op->dsa.depth_writemask = write;
            }
        if (stencil) {
            for (unsigned i = 0; i < ARRAY_SIZE(funcs); i++) {
                struct render_op *op = op_add("stencil-func=%s", funcs[i]);
                op->dsa.stencil[0] = (struct pipe_stencil_state){
                    .enabled = 1, .func = i, .valuemask = 0xff, .writemask = 0xff};
            }
            static const char *const when[] = {"fail", "zfail", "zpass"};
            for (unsigned w = 0; w < 3; w++)
                for (unsigned i = 0; i < ARRAY_SIZE(stencil_ops); i++) {
                    struct render_op *op = op_add("stencil-%s=%s", when[w], stencil_ops[i]);
                    struct pipe_stencil_state *s = &op->dsa.stencil[0];
                    *s = (struct pipe_stencil_state){
                        .enabled = 1, .func = PIPE_FUNC_LESS, .valuemask = 0xff, .writemask = 0xff};
                    if (w == 0)
                        s->fail_op = i;
                    else if (w == 1)
                        s->zfail_op = i;
                    else
                        s->zpass_op = i;
                    op->dsa.depth_enabled = 1, op->dsa.depth_func = PIPE_FUNC_LESS;
                }
            struct render_op *op = op_add("stencil-two-sided");
            op->dsa.stencil[0] = (struct pipe_stencil_state){.enabled = 1,
                                                             .func = PIPE_FUNC_EQUAL,
                                                             .zpass_op = PIPE_STENCIL_OP_INCR,
                                                             .valuemask = 0xff,
                                                             .writemask = 0xff};
            op->dsa.stencil[1] = (struct pipe_stencil_state){.enabled = 1,
                                                             .func = PIPE_FUNC_NOTEQUAL,
                                                             .zpass_op = PIPE_STENCIL_OP_DECR,
                                                             .valuemask = 0x0f,
                                                             .writemask = 0xf0};
        }
        struct render_op *op = op_add("polygon-offset");
        op->offset = true, op->dsa.depth_enabled = 1, op->dsa.depth_writemask = 1;
        op->dsa.depth_func = PIPE_FUNC_LESS;
        op = op_add("clear-depth");
        op->kind = OP_CLEAR, op->clear = PIPE_CLEAR_DEPTH;
        if (stencil) {
            op = op_add("clear-stencil");
            op->kind = OP_CLEAR, op->clear = PIPE_CLEAR_STENCIL;
        }
        op = op_add("clear-scissored");
        op->kind = OP_CLEAR, op->clear = PIPE_CLEAR_DEPTHSTENCIL, op->scissored = true;
        for (unsigned z = 0; z < 4 && render_sizes[t][z][0]; z++)
            for (unsigned o = 0; o < op_count; o++) {
                const struct fb_use u = {.t = t,
                                         .colour = colour,
                                         .zs = format,
                                         .zs_target = targets[t].target,
                                         .w = render_sizes[t][z][0],
                                         .h = render_sizes[t][z][1],
                                         .d = 1,
                                         .zw = render_sizes[t][z][0],
                                         .zh = render_sizes[t][z][1]};
                render_case(&u, &ops[o]);
            }
    }
}

/* ---- vertex and index buffers, constant buffers (B1, B2, B3) ---- */

/* A buffer of BYTES holding DATA (NULL: zeroes), or NULL when its creation fails. */
static struct pipe_resource *buffer(unsigned bind, unsigned bytes, const void *data)
{
    struct pipe_resource *b = pipe_buffer_create(screen, bind, PIPE_USAGE_DEFAULT, bytes);
    if (b && data)
        pipe_buffer_write(ctx, b, 0, bytes, data);
    return b;
}

/* A draw of COUNT vertices in MODE: positions from a user array (element 0), attribute 1 of
 * FORMAT from buffer 1 at OFFSET and STRIDE, from a buffer or a user array (USER); INDEX_SIZE 0:
 * not indexed, else an index buffer of that size counting 0..COUNT-1 (FIRST + i: a span). */
struct vertex_use {
    enum mesa_prim mode;
    enum pipe_format format;
    unsigned count, stride, offset, index_size, first_index;
    bool user;
};
static void vertex_case(const struct vertex_use *u)
{
    if (only && fnmatch(only, case_id, 0))
        return;
    if (listing) {
        printf("%s\n", case_id);
        cases++;
        return;
    }
    const unsigned vertices = u->first_index + u->count;
    const unsigned element = util_format_get_blocksize(u->format);
    const unsigned bytes = u->offset + (vertices - 1) * u->stride + element;
    float *position = calloc(vertices, 4 * sizeof(float));
    uint8_t *attribute = calloc(1, bytes);
    CHECK(position && attribute);
    for (unsigned i = 0; i < vertices; i++) { /* around the centre */
        const float a = (float)(i % 360) * 0.0174533f * 47.0f;
        position[4 * i] = 0.9f * cosf(a), position[4 * i + 1] = 0.9f * sinf(a);
        position[4 * i + 3] = 1;
    }
    for (unsigned i = 0; i < bytes; i++)
        attribute[i] = (uint8_t)(i * 37u + 11u);
    const struct pipe_vertex_element e[2] = {{.src_offset = 0,
                                              .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                              .src_stride = 16,
                                              .vertex_buffer_index = 0},
                                             {.src_offset = (uint16_t)u->offset,
                                              .src_format = u->format,
                                              .src_stride = (uint16_t)u->stride,
                                              .vertex_buffer_index = 1}};
    void *el = ctx->create_vertex_elements_state(ctx, 2, e);
    struct pipe_resource *vb = u->user ? NULL : buffer(PIPE_BIND_VERTEX_BUFFER, bytes, attribute);
    void *indices = NULL;
    struct pipe_resource *ib = NULL;
    if (u->index_size) {
        indices = calloc(u->count, u->index_size);
        CHECK(indices);
        for (unsigned i = 0; i < u->count; i++) {
            const uint32_t v = u->first_index + i;
            if (u->index_size == 1)
                ((uint8_t *)indices)[i] = (uint8_t)v;
            else if (u->index_size == 2)
                ((uint16_t *)indices)[i] = (uint16_t)v;
            else
                ((uint32_t *)indices)[i] = v;
        }
        ib = buffer(PIPE_BIND_INDEX_BUFFER, u->count * u->index_size, indices);
    }
    const char *created = !el                    ? "create_vertex_elements_state"
                          : !u->user && !vb      ? "pipe_buffer_create"
                          : u->index_size && !ib ? "pipe_buffer_create (indices)"
                                                 : NULL;
    if (!created) {
        bind(vs_plain, fs_colour);
        ctx->bind_vertex_elements_state(ctx, el);
        const struct pipe_vertex_buffer vbs[2] = {
            {.is_user_buffer = true, .buffer.user = position},
            u->user ? (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = attribute}
                    : (struct pipe_vertex_buffer){.buffer.resource = vb}};
        ctx->set_vertex_buffers(ctx, 2, vbs);
        const struct pipe_draw_info info = {.mode = u->mode,
                                            .instance_count = 1,
                                            .index_size = u->index_size,
                                            .index.resource = ib,
                                            .min_index = u->first_index,
                                            .max_index = vertices - 1};
        const struct pipe_draw_start_count_bias draw = {.start = u->index_size ? 0 : u->first_index,
                                                        .count = u->count};
        ctx->draw_vbo(ctx, &info, 0, NULL, &draw, 1);
    }
    case_end(created, true);
    ctx->set_vertex_buffers(ctx, 0, NULL);
    ctx->bind_vertex_elements_state(ctx, elements);
    if (el)
        ctx->delete_vertex_elements_state(ctx, el);
    pipe_resource_reference(&vb, NULL);
    pipe_resource_reference(&ib, NULL);
    free(indices);
    free(position);
    free(attribute);
}

/* B1: every vertex-buffer claim at strides {its size, its size + 4, max_vertex_attrib_stride} x
 * relative offsets {0, 4, max_vertex_element_src_offset} x {a buffer, a user array}, and indexed
 * with u8, u16 and u32 indices. */
static void vertex_formats(void)
{
    const unsigned strides_max = screen->caps.max_vertex_attrib_stride,
                   offset_max = screen->caps.max_vertex_element_src_offset;
    for (unsigned f = 1; f < PIPE_FORMAT_COUNT; f++) {
        const enum pipe_format format = (enum pipe_format)f;
        if (!screen->is_format_supported(screen, format, PIPE_BUFFER, 0, 0,
                                         PIPE_BIND_VERTEX_BUFFER))
            continue;
        const unsigned size = util_format_get_blocksize(format);
        const unsigned strides[3] = {size, size + 4, strides_max}, offsets[3] = {0, 4, offset_max};
        for (unsigned s = 0; s < 3; s++)
            for (unsigned o = 0; o < 3; o++)
                for (unsigned user = 0; user < 2; user++) {
                    if (!screen->caps.user_vertex_buffers && user)
                        continue;
                    case_begin("B1/-/%s/stride=%u,offset=%u,source=%s",
                               util_format_short_name(format), strides[s], offsets[o],
                               user ? "user" : "buffer");
                    const struct vertex_use u = {.mode = MESA_PRIM_TRIANGLES,
                                                 .format = format,
                                                 .count = 3,
                                                 .stride = strides[s],
                                                 .offset = offsets[o],
                                                 .user = user};
                    vertex_case(&u);
                }
        for (unsigned i = 1; i <= 4; i *= 2) {
            case_begin("B1/-/%s/stride=%u,offset=0,source=buffer,index=u%u",
                       util_format_short_name(format), size, 8 * i);
            const struct vertex_use u = {.mode = MESA_PRIM_TRIANGLES,
                                         .format = format,
                                         .count = 3,
                                         .stride = size,
                                         .index_size = i};
            vertex_case(&u);
        }
    }
}

/* B2: every claimed primitive mode x {not indexed, u8, u16, u32} over 12 vertices; a fan and a
 * loop of 100000 vertices, not indexed and u32. B3's index spans: u8 small; u16 small and the
 * last index 65535; u32 small, 65535 and past 65536. */
static void primitives(void)
{
    static const char *const modes[] = {
        "POINTS",         "LINES",        "LINE_LOOP", "LINE_STRIP", "TRIANGLES",
        "TRIANGLE_STRIP", "TRIANGLE_FAN", "QUADS",     "QUAD_STRIP", "POLYGON"};
    const unsigned claimed = screen->caps.supported_prim_modes;
    for (unsigned m = 0; m < ARRAY_SIZE(modes); m++) {
        if (!(claimed & (1u << m)))
            continue;
        for (unsigned i = 0; i <= 4; i = i ? 2 * i : 1) {
            case_begin("B2/-/r32g32b32a32_float/mode=%s,index=%s%.0u", modes[m], i ? "u" : "none",
                       8 * i);
            const struct vertex_use u = {.mode = (enum mesa_prim)m,
                                         .format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                         .count = 12,
                                         .stride = 16,
                                         .index_size = i};
            vertex_case(&u);
        }
    }
    static const enum mesa_prim long_modes[] = {MESA_PRIM_TRIANGLE_FAN, MESA_PRIM_LINE_LOOP};
    for (unsigned m = 0; m < 2; m++)
        for (unsigned i = 0; i <= 4; i += 4) {
            if (!(claimed & (1u << long_modes[m])))
                continue;
            case_begin("B2/-/r32g32b32a32_float/mode=%s,count=100000,index=%s",
                       modes[long_modes[m]], i ? "u32" : "none");
            const struct vertex_use u = {.mode = long_modes[m],
                                         .format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                         .count = 100000,
                                         .stride = 16,
                                         .index_size = i};
            vertex_case(&u);
        }
}

static void index_spans(void)
{
    static const struct {
        unsigned size, first;
        const char *span;
    } spans[] = {{1, 0, "small"}, {2, 0, "small"},     {2, 65533, "65535"},
                 {4, 0, "small"}, {4, 65533, "65535"}, {4, 65536, "65536+"}};
    for (unsigned s = 0; s < ARRAY_SIZE(spans); s++) {
        case_begin("B3/-/r32g32b32a32_float/index=u%u,span=%s", 8 * spans[s].size, spans[s].span);
        const struct vertex_use u = {.mode = MESA_PRIM_TRIANGLES,
                                     .format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                     .count = 3,
                                     .stride = 16,
                                     .index_size = spans[s].size,
                                     .first_index = spans[s].first};
        vertex_case(&u);
    }
}

/* B3's constant buffers: 16 bytes and the stage's max_const_buffer0_size, read directly, at an
 * index from the buffer itself, in a branch and in a loop (the vertex stage: the fragment
 * stage's max_control_flow_depth is 0, so GL flattens its branches and unrolls its loops). */
static void constant_buffers(void)
{
    static const char *const reads[] = {"direct", "indexed", "branch", "loop"};
    for (unsigned stage = 0; stage < 2; stage++) {
        const bool vertex = stage == 0;
        const mesa_shader_stage s = vertex ? MESA_SHADER_VERTEX : MESA_SHADER_FRAGMENT;
        const unsigned flow = screen->shader_caps[s].max_control_flow_depth;
        const unsigned sizes[2] = {16, screen->shader_caps[s].max_const_buffer0_size};
        for (unsigned z = 0; z < 2; z++)
            for (unsigned r = 0; r < ARRAY_SIZE(reads); r++) {
                if (r >= 2 && !flow)
                    continue;
                if (r == 1 && !screen->shader_caps[s].indirect_const_addr)
                    continue;
                /* a fragment indexed read is S1's, through GLSL: st's NIR gives the array's
                 * range, a TGSI CONST[ADDR] read reaches the backend without one */
                if (r == 1 && !vertex)
                    continue;
                case_begin("B3/-/-/stage=%s,bytes=%u,read=%s", vertex ? "vertex" : "fragment",
                           sizes[z], reads[r]);
                if (only && fnmatch(only, case_id, 0))
                    continue;
                if (listing) {
                    printf("%s\n", case_id);
                    cases++;
                    continue;
                }
                const unsigned last = sizes[z] / 16 - 1;
                char text[1024], read[256];
                /* the read: slot LAST (direct), slot CONST[0][0].x (indexed: holds LAST), or
                 * LAST under an IF on slot 0, or in a loop that runs once */
                if (r == 0)
                    snprintf(read, sizeof(read),
                             "  0: MOV TEMP[0], CONST[0][%u]\n  1: NOP\n"
                             "  2: NOP\n  3: NOP\n  4: NOP\n",
                             last);
                else if (r == 1)
                    snprintf(read, sizeof(read),
                             "  0: ARL ADDR[0].x, CONST[0][0].xxxx\n"
                             "  1: MOV TEMP[0], CONST[0][ADDR[0].x]\n  2: NOP\n  3: NOP\n"
                             "  4: NOP\n");
                else if (r == 2)
                    snprintf(read, sizeof(read),
                             "  0: MOV TEMP[0], CONST[0][0]\n"
                             "  1: IF CONST[0][0].xxxx :3\n"
                             "  2:   MOV TEMP[0], CONST[0][%u]\n"
                             "  3: ENDIF\n  4: NOP\n",
                             last);
                else
                    snprintf(read, sizeof(read),
                             "  0: MOV TEMP[0], CONST[0][0]\n"
                             "  1: BGNLOOP :4\n"
                             "  2:   ADD TEMP[0], TEMP[0], CONST[0][%u]\n"
                             "  3:   BRK\n"
                             "  4: ENDLOOP :2\n",
                             last);
                if (vertex)
                    snprintf(text, sizeof(text),
                             "VERT\nDCL IN[0]\nDCL OUT[0], POSITION\nDCL OUT[1], GENERIC[0]\n"
                             "DCL CONST[0][0..%u]\nDCL TEMP[0]\nDCL ADDR[0]\n%s"
                             "  5: MOV OUT[0], IN[0]\n  6: MOV OUT[1], TEMP[0]\n  7: END\n",
                             last, read);
                else
                    snprintf(text, sizeof(text),
                             "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\n"
                             "DCL CONST[0][0..%u]\nDCL TEMP[0]\nDCL ADDR[0]\n%s"
                             "  5: ADD OUT[0], TEMP[0], IN[0]\n  6: END\n",
                             last, read);
                void *program = shader(vertex, text);
                float *values = calloc(sizes[z], 1);
                CHECK(values);
                values[0] = (float)last;
                values[4 * last + 1] = 0.5f;
                if (!program) {
                    free(values);
                    case_end(vertex ? "create_vs_state" : "create_fs_state", true);
                    continue;
                }
                bind(vertex ? program : vs_plain, vertex ? fs_colour : program);
                const struct pipe_constant_buffer cb = {.buffer_size = sizes[z],
                                                        .user_buffer = values};
                ctx->set_constant_buffer(ctx, s, 0, &cb);
                const float coord[3][3] = {{0.5f, 0.25f, 1}, {0.5f, 0.25f, 1}, {0.5f, 0.25f, 1}};
                triangle(coord, 1.0f);
                case_end(NULL, true);
                ctx->set_constant_buffer(ctx, s, 0, NULL);
                bind(vs_plain, fs_colour);
                if (vertex)
                    ctx->delete_vs_state(ctx, program);
                else
                    ctx->delete_fs_state(ctx, program);
                free(values);
            }
    }
}

/* ---- display targets (D1) ---- */

/* D1: every display-target, scanout, shared and linear claim of TARGET: created at 64 (1D) or
 * 64x64, 1024x600 and 2048x2048, exported as a dma-buf, imported from it, and mapped for reading
 * and writing. The table's screen is a render node's, which has no KMS namespace (a KMS-handle
 * export there is answered, not given: GBM on a render node); KMS handles are the DDX's and the
 * GBM tests'. */
static void display_targets(unsigned t)
{
    static const struct {
        const char *name;
        unsigned bind;
    } binds[] = {{"display-target", PIPE_BIND_DISPLAY_TARGET},
                 {"scanout", PIPE_BIND_SCANOUT},
                 {"shared", PIPE_BIND_SHARED},
                 {"linear", PIPE_BIND_LINEAR}};
    static const char *const ops[] = {"create", "export", "import", "map"};
    static const unsigned sizes[3][2] = {{64, 64}, {1024, 600}, {2048, 2048}};
    const enum pipe_texture_target target_kind = targets[t].target;
    for (unsigned f = 1; f < PIPE_FORMAT_COUNT; f++)
        for (unsigned b = 0; b < ARRAY_SIZE(binds); b++) {
            const enum pipe_format format = (enum pipe_format)f;
            if (!screen->is_format_supported(screen, format, target_kind, 0, 0, binds[b].bind))
                continue;
            for (unsigned z = 0; z < 3; z++)
                for (unsigned o = 0; o < ARRAY_SIZE(ops); o++) {
                    const unsigned w = sizes[z][0],
                                   h = target_kind == PIPE_TEXTURE_1D ? 1 : sizes[z][1];
                    if (h > 1)
                        case_begin("D1/%s/%s/bind=%s,size=%ux%u,op=%s", targets[t].name,
                                   util_format_short_name(format), binds[b].name, w, h, ops[o]);
                    else
                        case_begin("D1/%s/%s/bind=%s,size=%u,op=%s", targets[t].name,
                                   util_format_short_name(format), binds[b].name, w, ops[o]);
                    if (only && fnmatch(only, case_id, 0))
                        continue;
                    if (listing) {
                        printf("%s\n", case_id);
                        cases++;
                        continue;
                    }
                    struct pipe_resource *r =
                        resource(target_kind, format, w, h, 1, 0,
                                 binds[b].bind | PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW);
                    if (!r) {
                        case_end("resource_create", false);
                        continue;
                    }
                    const char *failed_at = NULL;
                    struct pipe_resource *imported = NULL;
                    struct winsys_handle handle = {.type = WINSYS_HANDLE_TYPE_FD};
                    if ((o == 1 || o == 2) &&
                        !screen->resource_get_handle(screen, ctx, r, &handle,
                                                     PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE))
                        failed_at = "resource_get_handle";
                    if (!failed_at && o == 2) {
                        imported = screen->resource_from_handle(
                            screen, r, &handle, PIPE_HANDLE_USAGE_FRAMEBUFFER_WRITE);
                        if (!imported)
                            failed_at = "resource_from_handle";
                    }
                    if (!failed_at && o == 3) {
                        struct pipe_transfer *transfer = NULL;
                        const struct pipe_box box = {
                            .width = (int)w, .height = (int16_t)h, .depth = 1};
                        void *map =
                            ctx->texture_map(ctx, r, 0, PIPE_MAP_READ_WRITE, &box, &transfer);
                        if (!map)
                            failed_at = "texture_map";
                        else {
                            ((uint32_t *)map)[0] ^= 0xffffffffu;
                            ctx->texture_unmap(ctx, transfer);
                        }
                    }
                    if (handle.handle)
                        close((int)handle.handle); /* the dma-buf (an import holds its own) */
                    case_end(failed_at, false);
                    pipe_resource_reference(&imported, NULL);
                    pipe_resource_reference(&r, NULL);
                }
        }
}

/* ---- caps at their published limits (L1), frame size limits (L2) ---- */

/* Begins a one-off case NAME of SECTION; false: listed or not selected, nothing to run. */
static bool one_case(const char *fmt, ...)
{
    char name[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(name, sizeof(name), fmt, ap);
    va_end(ap);
    case_begin("%s/-/-/%s", section, name);
    if (only && fnmatch(only, case_id, 0))
        return false;
    if (listing) {
        printf("%s\n", case_id);
        cases++;
        return false;
    }
    return true;
}

/* COUNT vertices of MODE around the target's centre, colours from IN[1], under rasterizer RS. */
static void primitive(enum mesa_prim mode, unsigned count, const struct pipe_rasterizer_state *rs,
                      void *vs, void *fs)
{
    void *r = ctx->create_rasterizer_state(ctx, rs);
    if (!r)
        return case_end("create_rasterizer_state", true);
    float v[12][8];
    for (unsigned i = 0; i < count && i < 12; i++) {
        const float a = (float)i * 0.523599f;
        const float p[8] = {0.8f * cosf(a), 0.8f * sinf(a), 0, 1, 0.25f, 0.5f, 0.75f, 1};
        memcpy(v[i], p, sizeof(p));
    }
    bind(vs, fs);
    ctx->bind_rasterizer_state(ctx, r);
    const struct pipe_vertex_buffer vb = {.is_user_buffer = true, .buffer.user = v};
    ctx->set_vertex_buffers(ctx, 1, &vb);
    const struct pipe_draw_info info = {.mode = mode, .instance_count = 1, .max_index = count - 1};
    const struct pipe_draw_start_count_bias draw = {.start = 0, .count = count};
    ctx->draw_vbo(ctx, &info, 0, NULL, &draw, 1);
    case_end(NULL, true);
    ctx->bind_rasterizer_state(ctx, raster);
    ctx->delete_rasterizer_state(ctx, r);
}

static struct pipe_rasterizer_state plain_raster(void)
{
    struct pipe_rasterizer_state rs = {0};
    rs.half_pixel_center = rs.bottom_edge_rule = true;
    rs.depth_clip_near = rs.depth_clip_far = true;
    rs.fill_front = rs.fill_back = PIPE_POLYGON_MODE_FILL;
    rs.line_width = rs.point_size = 1.0f;
    return rs;
}

static void limits_l1(void)
{
    /* textures at the size and level limits */
    const struct {
        unsigned t, size[3];
        bool chain;
        unsigned min, wrap;
    } textures[] = {{1, {2048, 2048, 1}, false, 1, 2},
                    {1, {2048, 2048, 1}, true, 5, 0},
                    {3, {128, 128, 128}, true, 5, 0},
                    {2, {512, 512, 1}, true, 5, 2}};
    for (unsigned i = 0; i < ARRAY_SIZE(textures); i++) {
        struct texture_use u = base_use(textures[i].t, PIPE_FORMAT_B8G8R8A8_UNORM, textures[i].size,
                                        textures[i].chain, textures[i].min, 1, textures[i].wrap);
        texture_case(&u);
    }
    struct pipe_rasterizer_state rs = plain_raster();
    const float widths[] = {1.0f, screen->caps.max_line_width};
    for (unsigned i = 0; i < 2; i++)
        if (one_case("lines,width=%g", (double)widths[i])) {
            rs = plain_raster(), rs.line_width = widths[i];
            primitive(MESA_PRIM_LINES, 12, &rs, vs_plain, fs_colour);
        }
    if (one_case("lines,smooth,width=%g", (double)screen->caps.max_line_width_aa)) {
        rs = plain_raster(), rs.line_smooth = true, rs.line_width = screen->caps.max_line_width_aa;
        primitive(MESA_PRIM_LINES, 12, &rs, vs_plain, fs_colour);
    }
    const float sizes[] = {1.0f, screen->caps.max_point_size};
    for (unsigned i = 0; i < 2; i++)
        if (one_case("points,size=%g", (double)sizes[i])) {
            rs = plain_raster(), rs.point_size = sizes[i];
            primitive(MESA_PRIM_POINTS, 12, &rs, vs_plain, fs_colour);
        }
    if (one_case("points,sprite,size=%g", (double)screen->caps.max_point_size)) {
        rs = plain_raster(), rs.point_size = screen->caps.max_point_size;
        rs.point_quad_rasterization = true, rs.sprite_coord_enable = 1;
        void *vs = shader(true, "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\n"
                                "DCL OUT[1], TEXCOORD[0]\n  0: MOV OUT[0], IN[0]\n"
                                "  1: MOV OUT[1], IN[1]\n  2: END\n");
        void *fs = shader(false, "FRAG\nDCL IN[0], TEXCOORD[0], PERSPECTIVE\nDCL OUT[0], COLOR\n"
                                 "  0: MOV OUT[0], IN[0]\n  1: END\n");
        if (vs && fs)
            primitive(MESA_PRIM_POINTS, 12, &rs, vs, fs);
        else
            case_end(!vs ? "create_vs_state" : "create_fs_state", true);
        bind(vs_plain, fs_colour);
        if (vs)
            ctx->delete_vs_state(ctx, vs);
        if (fs)
            ctx->delete_fs_state(ctx, fs);
    }
    if (one_case("points,smooth,size=%g", (double)screen->caps.max_point_size_aa)) {
        rs = plain_raster(), rs.point_smooth = true, rs.point_size = screen->caps.max_point_size_aa;
        primitive(MESA_PRIM_POINTS, 12, &rs, vs_plain, fs_colour);
    }
    if (screen->caps.polygon_stipple && one_case("polygon-stipple")) {
        struct pipe_poly_stipple stipple;
        for (unsigned i = 0; i < 32; i++)
            stipple.stipple[i] = i & 1 ? 0xaaaaaaaau : 0x55555555u;
        ctx->set_polygon_stipple(ctx, &stipple);
        rs = plain_raster(), rs.poly_stipple_enable = true;
        primitive(MESA_PRIM_TRIANGLES, 3, &rs, vs_plain, fs_colour);
    }
    /* fragment coordinates in each claimed convention */
    for (unsigned origin = 0; origin < 2; origin++)
        for (unsigned centre = 0; centre < 2; centre++) {
            if (!(origin ? screen->caps.fs_coord_origin_lower_left
                         : screen->caps.fs_coord_origin_upper_left) ||
                !(centre ? screen->caps.fs_coord_pixel_center_integer
                         : screen->caps.fs_coord_pixel_center_half_integer))
                continue;
            if (!one_case("fs-coord,origin=%s,centre=%s", origin ? "lower-left" : "upper-left",
                          centre ? "integer" : "half-integer"))
                continue;
            char text[512];
            snprintf(text, sizeof(text),
                     "FRAG\nPROPERTY FS_COORD_ORIGIN %s\nPROPERTY FS_COORD_PIXEL_CENTER %s\n"
                     "DCL IN[0], POSITION, LINEAR\nDCL OUT[0], COLOR\nIMM[0] FLT32 {0.015625, "
                     "0.015625, 1.0, 1.0}\n  0: MUL OUT[0], IN[0], IMM[0]\n  1: END\n",
                     origin ? "LOWER_LEFT" : "UPPER_LEFT", centre ? "INTEGER" : "HALF_INTEGER");
            void *fs = shader(false, text);
            if (!fs) {
                case_end("create_fs_state", true);
                continue;
            }
            rs = plain_raster();
            primitive(MESA_PRIM_TRIANGLES, 3, &rs, vs_plain, fs);
            bind(vs_plain, fs_colour);
            ctx->delete_fs_state(ctx, fs);
        }
    /* every vertex input fed from its own vertex buffer */
    const unsigned inputs =
        MIN2(screen->shader_caps[MESA_SHADER_VERTEX].max_inputs, screen->caps.max_vertex_buffers);
    if (one_case("vertex-buffers=%u", inputs)) {
        char text[4096];
        size_t n = (size_t)snprintf(text, sizeof(text), "VERT\n");
        for (unsigned i = 0; i < inputs; i++)
            n += (size_t)snprintf(text + n, sizeof(text) - n, "DCL IN[%u]\n", i);
        n += (size_t)snprintf(text + n, sizeof(text) - n,
                              "DCL OUT[0], POSITION\nDCL OUT[1], GENERIC[0]\nDCL TEMP[0]\n"
                              "  0: MOV OUT[0], IN[0]\n  1: MOV TEMP[0], IN[1]\n");
        for (unsigned i = 2; i < inputs; i++)
            n += (size_t)snprintf(text + n, sizeof(text) - n,
                                  "  %u: ADD TEMP[0], TEMP[0], IN[%u]\n", i, i);
        snprintf(text + n, sizeof(text) - n, "  %u: MOV OUT[1], TEMP[0]\n  %u: END\n", inputs,
                 inputs + 1);
        void *vs = shader(true, text);
        struct pipe_vertex_element e[PIPE_MAX_ATTRIBS];
        struct pipe_vertex_buffer vb[PIPE_MAX_ATTRIBS];
        static float data[PIPE_MAX_ATTRIBS][3][4];
        for (unsigned i = 0; i < inputs; i++) {
            e[i] = (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                                .src_stride = 16,
                                                .vertex_buffer_index = i};
            vb[i] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = data[i]};
            for (unsigned k = 0; k < 3; k++)
                data[i][k][0] = k == 1 ? 1.0f : -1.0f, data[i][k][1] = k == 2 ? 1.0f : -1.0f,
                data[i][k][3] = 1.0f;
        }
        void *el = ctx->create_vertex_elements_state(ctx, inputs, e);
        if (!vs || !el)
            case_end(!vs ? "create_vs_state" : "create_vertex_elements_state", true);
        else {
            bind(vs, fs_colour);
            ctx->bind_vertex_elements_state(ctx, el);
            ctx->set_vertex_buffers(ctx, inputs, vb);
            const struct pipe_draw_info info = {
                .mode = MESA_PRIM_TRIANGLES, .instance_count = 1, .max_index = 2};
            const struct pipe_draw_start_count_bias draw = {.start = 0, .count = 3};
            ctx->draw_vbo(ctx, &info, 0, NULL, &draw, 1);
            case_end(NULL, true);
        }
        ctx->set_vertex_buffers(ctx, 0, NULL);
        bind(vs_plain, fs_colour);
        if (el)
            ctx->delete_vertex_elements_state(ctx, el);
        if (vs)
            ctx->delete_vs_state(ctx, vs);
    }
    /* an occlusion query over a plain draw and over one whose fragments are all discarded */
    for (unsigned discard = 0; discard < 2 && screen->caps.occlusion_query; discard++) {
        if (!one_case("occlusion-query,%s", discard ? "discarding" : "plain"))
            continue;
        void *fs = discard ? shader(false, "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\n"
                                           "DCL OUT[0], COLOR\n  0: KILL\n"
                                           "  1: MOV OUT[0], IN[0]\n  2: END\n")
                           : fs_colour;
        struct pipe_query *q = ctx->create_query(ctx, PIPE_QUERY_OCCLUSION_COUNTER, 0);
        if (!fs || !q) {
            case_end(!q ? "create_query" : "create_fs_state", true);
        } else {
            ctx->begin_query(ctx, q);
            const struct pipe_rasterizer_state r0 = plain_raster();
            void *r = ctx->create_rasterizer_state(ctx, &r0);
            bind(vs_plain, fs);
            ctx->bind_rasterizer_state(ctx, r);
            const float coord[3][3] = {{0.5f, 0.25f, 1}, {0.5f, 0.25f, 1}, {0.5f, 0.25f, 1}};
            triangle(coord, 1.0f);
            ctx->end_query(ctx, q);
            union pipe_query_result result;
            const bool got = ctx->get_query_result(ctx, q, true, &result);
            case_end(got ? NULL : "get_query_result", true);
            ctx->bind_rasterizer_state(ctx, raster);
            ctx->delete_rasterizer_state(ctx, r);
        }
        bind(vs_plain, fs_colour);
        if (q)
            ctx->destroy_query(ctx, q);
        if (discard && fs)
            ctx->delete_fs_state(ctx, fs);
    }
    /* a robust context (ARB_robustness: robust buffer access, reset notification) draws */
    if (screen->caps.robust_buffer_access_behavior && one_case("robust-context")) {
        context_end();
        context_flags = PIPE_CONTEXT_ROBUST_BUFFER_ACCESS | PIPE_CONTEXT_LOSE_CONTEXT_ON_RESET;
        context_start();
        bind(vs_plain, fs_colour);
        const float coord[3][3] = {{0.5f, 0.25f, 1}, {0.5f, 0.25f, 1}, {0.5f, 0.25f, 1}};
        triangle(coord, 1.0f);
        const enum pipe_reset_status status =
            screen->caps.device_reset_status_query && ctx->get_device_reset_status
                ? ctx->get_device_reset_status(ctx)
                : PIPE_NO_RESET;
        case_end(status == PIPE_NO_RESET ? NULL : "get_device_reset_status", true);
        context_end();
        context_flags = 0;
        context_start();
    }
}

/* L2: depth+stencil targets whose draw-mask scratch passes the kernel's DEPTH class (20 MiB at 5
 * bytes a pixel past ~2048x2048: 1536x1536 and 1920x1200 lie under it, the frame plans a split
 * where its own scratch is larger), and 1, 3 and 10 contexts of one process each drawing a heavy
 * program (each context's code in the per-fd CODE range). */
static void limits_l2(void)
{
    static const unsigned sizes[2][2] = {{1536, 1536}, {1920, 1200}};
    for (unsigned z = 0; z < 2; z++) {
        struct render_op op = {.kind = OP_DRAW};
        snprintf(op.name, sizeof(op.name), "draw");
        op.dsa.depth_enabled = 1, op.dsa.depth_writemask = 1, op.dsa.depth_func = PIPE_FUNC_LESS;
        op.dsa.stencil[0] = (struct pipe_stencil_state){.enabled = 1,
                                                        .func = PIPE_FUNC_ALWAYS,
                                                        .zpass_op = PIPE_STENCIL_OP_INCR,
                                                        .valuemask = 0xff,
                                                        .writemask = 0xff};
        const struct fb_use u = {.t = 1,
                                 .colour = PIPE_FORMAT_B8G8R8A8_UNORM,
                                 .zs = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                                 .zs_target = PIPE_TEXTURE_2D,
                                 .w = sizes[z][0],
                                 .h = sizes[z][1],
                                 .d = 1,
                                 .zw = sizes[z][0],
                                 .zh = sizes[z][1]};
        render_case(&u, &op);
    }
    static const unsigned counts[] = {1, 3, 10};
    char heavy[16384];
    size_t n = (size_t)snprintf(heavy, sizeof(heavy),
                                "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\n"
                                "DCL TEMP[0..1]\nIMM[0] FLT32 {0.999, 0.001, 0.5, 1.0}\n"
                                "  0: MOV TEMP[0], IN[0]\n");
    const unsigned body =
        MIN2(screen->shader_caps[MESA_SHADER_FRAGMENT].max_instructions, 384u) / 2;
    for (unsigned i = 1; i <= body; i++)
        n += (size_t)snprintf(heavy + n, sizeof(heavy) - n,
                              "  %u: MAD TEMP[%u], TEMP[%u], IMM[0].xxxx, IMM[0].yyyy\n", i, i & 1,
                              (i - 1) & 1);
    snprintf(heavy + n, sizeof(heavy) - n, "  %u: MOV OUT[0], TEMP[%u]\n  %u: END\n", body + 1,
             body & 1, body + 2);
    for (unsigned c = 0; c < ARRAY_SIZE(counts); c++) {
        if (!one_case("contexts=%u,heavy-program=%u", counts[c], body))
            continue;
        struct pipe_context *main_ctx = ctx;
        struct pipe_context *more[10] = {0};
        void *programs[10] = {0}, *vss[10] = {0}, *els[10] = {0}, *csos[10][3] = {{0}};
        const char *created = NULL;
        for (unsigned i = 0; i < counts[c] && !created; i++) {
            more[i] = screen->context_create(screen, NULL, 0);
            if (!more[i]) {
                created = "context_create";
                break;
            }
            ctx = more[i];
            vss[i] = shader(true, "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\n"
                                  "DCL OUT[1], GENERIC[0]\n  0: MOV OUT[0], IN[0]\n"
                                  "  1: MOV OUT[1], IN[1]\n  2: END\n");
            programs[i] = shader(false, heavy);
            const struct pipe_vertex_element e[2] = {
                {.src_offset = 0, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32},
                {.src_offset = 16, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = 32}};
            els[i] = ctx->create_vertex_elements_state(ctx, 2, e);
            struct pipe_blend_state b = {0};
            b.rt[0].colormask = PIPE_MASK_RGBA;
            const struct pipe_depth_stencil_alpha_state z = {0};
            const struct pipe_rasterizer_state r = plain_raster();
            csos[i][0] = ctx->create_blend_state(ctx, &b);
            csos[i][1] = ctx->create_depth_stencil_alpha_state(ctx, &z);
            csos[i][2] = ctx->create_rasterizer_state(ctx, &r);
            if (!vss[i] || !programs[i] || !els[i] || !csos[i][0] || !csos[i][1] || !csos[i][2]) {
                created = !programs[i] ? "create_fs_state"
                          : !vss[i]    ? "create_vs_state"
                                       : "a context's CSOs";
                break;
            }
            ctx->bind_blend_state(ctx, csos[i][0]);
            ctx->bind_depth_stencil_alpha_state(ctx, csos[i][1]);
            ctx->bind_rasterizer_state(ctx, csos[i][2]);
            struct pipe_framebuffer_state fb = {.width = 64, .height = 64, .nr_cbufs = 1};
            fb.cbufs[0] = (struct pipe_surface){.texture = target, .format = target->format};
            ctx->set_framebuffer_state(ctx, &fb);
            const struct pipe_viewport_state vp = {.scale = {32, 32, 0.5f},
                                                   .translate = {32, 32, 0.5f},
                                                   .swizzle_x = PIPE_VIEWPORT_SWIZZLE_POSITIVE_X,
                                                   .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
                                                   .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z,
                                                   .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W};
            ctx->set_viewport_states(ctx, 0, 1, &vp);
            ctx->bind_vertex_elements_state(ctx, els[i]);
            ctx->bind_vs_state(ctx, vss[i]);
            ctx->bind_fs_state(ctx, programs[i]);
        }
        for (unsigned i = 0; i < counts[c] && !created; i++) { /* each draws, then each flushes */
            ctx = more[i];
            const float coord[3][3] = {{0.5f, 0.25f, 1}, {0.5f, 0.25f, 1}, {0.5f, 0.25f, 1}};
            triangle(coord, 1.0f);
        }
        unsigned submits = 0;
        for (unsigned i = 0; i < counts[c] && !created; i++) {
            ctx = more[i];
            struct pipe_fence_handle *fence = NULL;
            ctx->flush(ctx, &fence, 0);
            if (fence)
                screen->fence_reference(screen, &fence, NULL);
        }
        submits = captable_kernel.submits;
        ctx = main_ctx;
        /* every context's draw reached the kernel: case_end's own flush adds none */
        if (!created && submits < counts[c])
            seen.skips++, snprintf(seen.why, sizeof(seen.why),
                                   "skipped: %u of %u contexts "
                                   "submitted",
                                   submits, counts[c]);
        case_end(created, false);
        for (unsigned i = 0; i < counts[c]; i++) {
            if (!more[i])
                continue;
            if (programs[i])
                more[i]->delete_fs_state(more[i], programs[i]);
            if (vss[i])
                more[i]->delete_vs_state(more[i], vss[i]);
            if (els[i])
                more[i]->delete_vertex_elements_state(more[i], els[i]);
            if (csos[i][0])
                more[i]->delete_blend_state(more[i], csos[i][0]);
            if (csos[i][1])
                more[i]->delete_depth_stencil_alpha_state(more[i], csos[i][1]);
            if (csos[i][2])
                more[i]->delete_rasterizer_state(more[i], csos[i][2]);
            more[i]->destroy(more[i]);
        }
    }
}

/* ---- rasterizer state (R3) ---- */

/* R3: one plain draw into the 64x64 target per rasterizer state, on each primitive class the
 * state applies to: line stipple; polygon modes x cull; smooth points and lines; edge flags; user
 * clip planes as st lowers them with clip_planes 0 (a distance varying and a fragment discard);
 * polygon stipple and polygon offset under LINE and POINT; flat shading with either provoking
 * vertex. */
/* A program a section uses across cases: made again on the context a stop replaced, deleted
 * only on the context it was made on (a stopped context's programs go with it). */
struct kept_program {
    const char *text;
    bool vertex;
    void *cso;
    unsigned serial;
};
static void *kept(struct kept_program *k)
{
    if (k->serial != context_serial)
        k->cso = shader(k->vertex, k->text), k->serial = context_serial;
    return k->cso;
}
static void kept_release(struct kept_program *k)
{
    if (ctx && k->cso && k->serial == context_serial) {
        if (k->vertex)
            ctx->delete_vs_state(ctx, k->cso);
        else
            ctx->delete_fs_state(ctx, k->cso);
    }
    k->cso = NULL, k->serial = 0;
}

static void rasterizer_states(void)
{
    static const char *const modes[] = {"FILL", "LINE", "POINT"};
    static const unsigned fills[] = {PIPE_POLYGON_MODE_FILL, PIPE_POLYGON_MODE_LINE,
                                     PIPE_POLYGON_MODE_POINT};
    static const char *const culls[] = {"none", "front", "back"};
    static const unsigned cull_faces[] = {PIPE_FACE_NONE, PIPE_FACE_FRONT, PIPE_FACE_BACK};
    struct pipe_rasterizer_state rs;
    static const unsigned factors[] = {1, 2, 256}, patterns[] = {0x00ff, 0xaaaa};
    for (unsigned f = 0; f < 3; f++)
        for (unsigned p = 0; p < 2; p++)
            for (unsigned smooth = 0; smooth < 2; smooth++)
                if (one_case("lines,stipple,factor=%u,pattern=0x%04x,smooth=%s", factors[f],
                             patterns[p], smooth ? "on" : "off")) {
                    rs = plain_raster(), rs.line_stipple_enable = true;
                    rs.line_stipple_factor = factors[f] - 1, rs.line_stipple_pattern = patterns[p];
                    rs.line_smooth = smooth;
                    primitive(MESA_PRIM_LINE_STRIP, 12, &rs, vs_plain, fs_colour);
                }
    for (unsigned front = 0; front < 3; front++)
        for (unsigned back = 0; back < 3; back++)
            for (unsigned cull = 0; cull < 3; cull++)
                if (one_case("triangles,polygon-mode=%s/%s,cull=%s", modes[front], modes[back],
                             culls[cull])) {
                    rs = plain_raster(), rs.fill_front = fills[front], rs.fill_back = fills[back];
                    rs.cull_face = cull_faces[cull];
                    /* st_update_rasterizer gives a culled face the other face's mode */
                    if (rs.cull_face == PIPE_FACE_FRONT)
                        rs.fill_front = rs.fill_back;
                    else if (rs.cull_face == PIPE_FACE_BACK)
                        rs.fill_back = rs.fill_front;
                    primitive(MESA_PRIM_TRIANGLES, 12, &rs, vs_plain, fs_colour);
                }
    for (unsigned smooth_lines = 0; smooth_lines < 2; smooth_lines++) {
        const float limit =
            smooth_lines ? screen->caps.max_line_width_aa : screen->caps.max_point_size_aa;
        const float values[2] = {1.0f, limit};
        for (unsigned i = 0; i < (limit > 1.0f ? 2u : 1u); i++)
            if (one_case("%s,smooth,%s=%g", smooth_lines ? "lines" : "points",
                         smooth_lines ? "width" : "size", (double)values[i])) {
                rs = plain_raster();
                if (smooth_lines)
                    rs.line_smooth = true, rs.line_width = values[i];
                else
                    rs.point_smooth = true, rs.point_size = values[i];
                primitive(smooth_lines ? MESA_PRIM_LINES : MESA_PRIM_POINTS, 12, &rs, vs_plain,
                          fs_colour);
            }
    }
    /* edge flags: a per-vertex attribute the vertex program passes on */
    struct kept_program edge = {.vertex = true,
                                .text = "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\n"
                                        "DCL OUT[1], GENERIC[0]\nDCL OUT[2], EDGEFLAG\n"
                                        "  0: MOV OUT[0], IN[0]\n  1: MOV OUT[1], IN[1]\n"
                                        "  2: MOV OUT[2], IN[1].wwww\n  3: END\n"};
    for (unsigned m = 1; m < 3; m++)
        if (one_case("triangles,edge-flags,polygon-mode=%s", modes[m])) {
            rs = plain_raster(), rs.fill_front = rs.fill_back = fills[m];
            void *vs_edge = kept(&edge);
            if (vs_edge)
                primitive(MESA_PRIM_TRIANGLES, 12, &rs, vs_edge, fs_colour);
            else
                case_end("create_vs_state", true);
        }
    bind(vs_plain, fs_colour);
    kept_release(&edge);
    /* user clip planes, st's lowering under clip_planes 0: the vertex program writes each plane's
     * distance into a varying, the fragment program discards where one is negative */
    static const unsigned planes[] = {1, 6};
    for (unsigned p = 0; p < 2; p++) {
        char vs_text[2048], fs_text[2048];
        size_t v = (size_t)snprintf(vs_text, sizeof(vs_text),
                                    "VERT\nDCL IN[0]\nDCL IN[1]\nDCL OUT[0], POSITION\n"
                                    "DCL OUT[1], GENERIC[0]\nDCL OUT[2], GENERIC[1]\n"
                                    "DCL OUT[3], GENERIC[2]\nDCL CONST[0][0..5]\n"
                                    "  0: MOV OUT[0], IN[0]\n  1: MOV OUT[1], IN[1]\n"
                                    "  2: MOV OUT[2], IN[0]\n  3: MOV OUT[3], IN[0]\n");
        for (unsigned i = 0; i < planes[p]; i++)
            v += (size_t)snprintf(vs_text + v, sizeof(vs_text) - v,
                                  "  %u: DP4 OUT[%u].%c, IN[0], CONST[0][%u]\n", 4 + i, 2 + i / 4,
                                  "xyzw"[i % 4], i);
        snprintf(vs_text + v, sizeof(vs_text) - v, "  %u: END\n", 4 + planes[p]);
        size_t q = (size_t)snprintf(fs_text, sizeof(fs_text),
                                    "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\n"
                                    "DCL IN[1], GENERIC[1], PERSPECTIVE\n"
                                    "DCL IN[2], GENERIC[2], PERSPECTIVE\nDCL OUT[0], COLOR\n");
        for (unsigned i = 0; i < planes[p]; i++)
            q += (size_t)snprintf(fs_text + q, sizeof(fs_text) - q,
                                  "  %u: KILL_IF IN[%u].%c%c%c%c\n", i, 1 + i / 4, "xyzw"[i % 4],
                                  "xyzw"[i % 4], "xyzw"[i % 4], "xyzw"[i % 4]);
        snprintf(fs_text + q, sizeof(fs_text) - q, "  %u: MOV OUT[0], IN[0]\n  %u: END\n",
                 planes[p], planes[p] + 1);
        struct kept_program clip_vs = {.vertex = true, .text = vs_text},
                            clip_fs = {.vertex = false, .text = fs_text};
        float values[6][4] = {{1, 0, 0, 0.5f},  {-1, 0, 0, 0.5f}, {0, 1, 0, 0.5f},
                              {0, -1, 0, 0.5f}, {0, 0, 1, 1},     {0, 0, -1, 1}};
        for (unsigned m = 0; m < 3; m++)
            if (one_case("clip-planes=%u,polygon-mode=%s", planes[p], modes[m])) {
                void *vs = kept(&clip_vs), *fs = kept(&clip_fs);
                if (!vs || !fs) {
                    case_end(!vs ? "create_vs_state" : "create_fs_state", true);
                    continue;
                }
                const struct pipe_constant_buffer cb = {.buffer_size = sizeof(values),
                                                        .user_buffer = values};
                ctx->set_constant_buffer(ctx, MESA_SHADER_VERTEX, 0, &cb);
                rs = plain_raster(), rs.fill_front = rs.fill_back = fills[m];
                primitive(MESA_PRIM_TRIANGLES, 12, &rs, vs, fs);
                ctx->set_constant_buffer(ctx, MESA_SHADER_VERTEX, 0, NULL);
            }
        bind(vs_plain, fs_colour);
        kept_release(&clip_vs);
        kept_release(&clip_fs);
    }
    for (unsigned m = 1; m < 3; m++) {
        if (screen->caps.polygon_stipple &&
            one_case("triangles,polygon-stipple,polygon-mode=%s", modes[m])) {
            struct pipe_poly_stipple stipple;
            for (unsigned i = 0; i < 32; i++)
                stipple.stipple[i] = i & 1 ? 0xaaaaaaaau : 0x55555555u;
            ctx->set_polygon_stipple(ctx, &stipple);
            rs = plain_raster(), rs.poly_stipple_enable = true;
            rs.fill_front = rs.fill_back = fills[m];
            primitive(MESA_PRIM_TRIANGLES, 12, &rs, vs_plain, fs_colour);
        }
        if (one_case("triangles,polygon-offset,polygon-mode=%s", modes[m])) {
            rs = plain_raster(), rs.fill_front = rs.fill_back = fills[m];
            rs.offset_line = m == 1, rs.offset_point = m == 2;
            rs.offset_units = 2.0f, rs.offset_scale = 1.0f;
            primitive(MESA_PRIM_TRIANGLES, 12, &rs, vs_plain, fs_colour);
        }
    }
    struct kept_program flat = {.vertex = false,
                                .text = "FRAG\nDCL IN[0], GENERIC[0], CONSTANT\nDCL OUT[0], COLOR\n"
                                        "  0: MOV OUT[0], IN[0]\n  1: END\n"};
    static const struct {
        const char *name;
        enum mesa_prim mode;
    } classes[] = {{"triangles", MESA_PRIM_TRIANGLES},
                   {"lines", MESA_PRIM_LINES},
                   {"points", MESA_PRIM_POINTS}};
    for (unsigned c = 0; c < 3; c++)
        for (unsigned first = 0; first < 2; first++)
            if (one_case("%s,flat,provoking=%s", classes[c].name, first ? "first" : "last")) {
                rs = plain_raster(), rs.flatshade = true, rs.flatshade_first = first;
                void *fs_flat = kept(&flat);
                if (fs_flat)
                    primitive(classes[c].mode, 12, &rs, vs_plain, fs_flat);
                else
                    case_end("create_fs_state", true);
            }
    bind(vs_plain, fs_colour);
    kept_release(&flat);
}

/* ---- sections ---- */
static void run_section(void)
{
    if (!strcmp(section, "F1-1d"))
        sampled(0, false);
    else if (!strcmp(section, "F1-2d"))
        sampled(1, false);
    else if (!strcmp(section, "F1-cube"))
        sampled(2, false);
    else if (!strcmp(section, "F1-3d"))
        sampled(3, false);
    else if (!strcmp(section, "F2"))
        sampled(4, false);
    else if (!strncmp(section, "R2-", 3) || !strncmp(section, "Z1-", 3)) {
        unsigned t = 0;
        while (t < ARRAY_SIZE(targets) && strcmp(section + 3, targets[t].name))
            t++;
        if (t == ARRAY_SIZE(targets)) {
            fprintf(stderr, "captable: no section %s\n", section);
            exit(2);
        }
        if (section[0] == 'R')
            rendered(t, true);
        else
            depth_targets(t);
    } else if (!strncmp(section, "F3-", 3) || !strncmp(section, "F4-", 3)) {
        unsigned t = 0;
        while (t < ARRAY_SIZE(targets) && strcmp(section + 3, targets[t].name))
            t++;
        if (t == ARRAY_SIZE(targets)) {
            fprintf(stderr, "captable: no section %s\n", section);
            exit(2);
        }
        if (section[1] == '3')
            sampled_addons(t);
        else
            shadowed(t);
    } else if (!strcmp(section, "V1-1d"))
        sampled(0, true);
    else if (!strcmp(section, "V1-2d"))
        sampled(1, true);
    else if (!strcmp(section, "V1-cube"))
        sampled(2, true);
    else if (!strcmp(section, "V1-3d"))
        sampled(3, true);
    else if (!strcmp(section, "V1-rect"))
        sampled(4, true);
    else if (!strcmp(section, "R1-1d"))
        rendered(0, false);
    else if (!strcmp(section, "R1-2d"))
        rendered(1, false);
    else if (!strcmp(section, "R1-cube"))
        rendered(2, false);
    else if (!strcmp(section, "R1-3d"))
        rendered(3, false);
    else if (!strcmp(section, "R1-rect"))
        rendered(4, false);
    else if (!strcmp(section, "B1"))
        vertex_formats();
    else if (!strcmp(section, "B2"))
        primitives();
    else if (!strcmp(section, "B3")) {
        index_spans();
        constant_buffers();
    } else if (!strcmp(section, "L1"))
        limits_l1();
    else if (!strcmp(section, "L2"))
        limits_l2();
    else if (!strcmp(section, "R3"))
        rasterizer_states();
    else if (!strncmp(section, "D1-", 3)) {
        unsigned t = 0;
        while (t < ARRAY_SIZE(targets) && strcmp(section + 3, targets[t].name))
            t++;
        if (t == ARRAY_SIZE(targets)) {
            fprintf(stderr, "captable: no section %s\n", section);
            exit(2);
        }
        display_targets(t);
    } else {
        fprintf(stderr, "captable: no section %s\n", section);
        exit(2);
    }
}

/* The ledger dump of the published screen, as text. */
static char *dump_text(size_t *bytes)
{
    char *text = NULL;
    FILE *memory = open_memstream(&text, bytes), *out = stdout;
    CHECK(memory);
    fflush(stdout);
    stdout = memory;
    ledger_dump(screen);
    stdout = out;
    fclose(memory);
    return text;
}

/* The PCI ids a device's drmGetDevice gives (the fake kernel's are fixed): no claim of the
 * screen, so neither side's lines of them are compared. */
static bool device_line(const char *line)
{
    return !strncmp(line, "ledger cap vendor_id ", 21) ||
           !strncmp(line, "ledger cap device_id ", 21) || !strncmp(line, "ledger cap pci_", 15);
}
/* Whether LINE (to its newline) is one of TEXT's lines. */
static bool has_line(const char *text, const char *line)
{
    const size_t n = strcspn(line, "\n");
    for (const char *at = text; *at; at += strcspn(at, "\n") + (at[strcspn(at, "\n")] != 0))
        if (strcspn(at, "\n") == n && !strncmp(at, line, n))
            return true;
    return false;
}
/* Every line of FROM that IN lacks, device lines aside (the first 40 printed): their count. */
static unsigned missing(const char *from, const char *in, const char *label)
{
    unsigned n = 0;
    for (const char *at = from; *at; at += strcspn(at, "\n") + (at[strcspn(at, "\n")] != 0))
        if (!device_line(at) && !has_line(in, at) && n++ < 40)
            printf("  %s %.*s\n", label, (int)strcspn(at, "\n"), at);
    return n;
}
/* captable-claims: the published screen's ledger lines against FILE, checked in beside the
 * table; a claim changed in a commit is RED here until the same commit regenerates FILE. */
static int claims(const char *file, char *screen_text)
{
    FILE *f = fopen(file, "r");
    CHECK(f);
    char *want = NULL;
    size_t size = 0;
    FILE *copy = open_memstream(&want, &size);
    CHECK(copy);
    for (int c; (c = fgetc(f)) != EOF;)
        fputc(c, copy);
    fclose(copy);
    fclose(f);
    const unsigned gone = missing(want, screen_text, "only in the file:  "),
                   added = missing(screen_text, want, "only on the screen:");
    free(want);
    free(screen_text);
    if (!gone && !added) {
        printf("captable-claims: the published screen matches %s\n", file);
        return 0;
    }
    printf("captable-claims: %u lines only in %s, %u only on the published screen; regenerate it:\n"
           "  poulsback-captable --dump | grep -Ev '^ledger cap (vendor_id|device_id|pci_)' > %s\n",
           gone, file, added, file);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: poulsback-captable SECTION [DIR] | --list SECTION | --dump | "
                        "--claims FILE\n");
        return 2;
    }
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1); /* no file in the caller's home */
    const int fd = captable_device();
    CHECK(fd >= 0);
    glsl_type_singleton_init_or_ref(); /* st holds one for its contexts: TGSI arrays need it */
    screen = poulsback_drm_screen_create(fd, NULL);
    CHECK(screen);
    if (!strcmp(argv[1], "--dump")) {
        size_t bytes;
        char *text = dump_text(&bytes);
        fwrite(text, 1, bytes, stdout);
        free(text);
        return 0;
    }
    if (!strcmp(argv[1], "--claims")) {
        CHECK(argc == 3);
        size_t bytes;
        char *text = dump_text(&bytes);
        return claims(argv[2], text);
    }
    listing = !strcmp(argv[1], "--list");
    section = listing ? (argc > 2 ? argv[2] : "") : argv[1];
    if (!listing && argc > 2) {
        load_rows(argv[2], "known-failing", false);
        load_rows(argv[2], "limits", true);
    }
    only = !listing && argc > 3 ? argv[3] : NULL;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if (!listing)
        context_start();
    run_section();
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double seconds =
        (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    if (listing) {
        printf("%u cases\n", cases);
        return 0;
    }
    unsigned stale = 0; /* a row of another section is that section's to judge, and a run
                         * of selected cases judges none */
    for (unsigned i = 0; i < row_count && !only; i++) {
        const size_t n = strcspn(rows[i].glob, "/");
        if (!rows[i].matched && !strncmp(rows[i].glob, section, n) && !section[n]) {
            stale++;
            printf("captable: STALE %s case %s\n", rows[i].id, rows[i].glob);
        }
    }
    printf("captable %s: %u cases, %u pass, %u known, %u limit, %u fail, %u xpass, %u stale, "
           "%.1f s\n",
           section, cases, passed, known, limits, failed, xpassed, stale, seconds);
    context_end();
    return failed || xpassed || stale ? 1 : 0;
}

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The core that the kernel names, carried from the screen to the programs and the frame: the same
 * calls on a screen of the SGX535 and on one of the SGX545, over the capability table's kernel
 * (test_captable_kernel.c), with the driver's own choice of cores (poulsback_drm_identify) held
 * open.
 *
 * - A cleared frame with a triangle is submitted on either core, and every program in it is for it.
 * - Textures are read on either core, each as it stores and names them (reads, words_in_turn,
 *   block_uploads), and only a level that a frame's store stays inside is a target (level_targets).
 * - What the SGX545 has no words for yet (enum sgx_frame_lack) is skipped by name there and drawn
 *   on the SGX535. The context goes on: the next cleared triangle is submitted.
 * - A triangle that discards and blends has the same pass of its own on either core (blended), and so
 *   has all that writes its depth, but on the SGX545 a polygon's edges, which it skips by name
 *   (own_depths).
 * - Under an occlusion query a draw that discards is two objects on the SGX545, the first of which
 *   counts, and one on the SGX535; in each frame that the query spans, and with a polygon offset,
 *   which both objects have. Where the writer refuses the object that counts, the draw is skipped; where it refuses
 *   only the draw behind that object, the context stops.
 * - A program with a colour, a coordinate or both draws smooth and flat on either core, counted and
 *   with a draw for each face, too: neither half of a pair is refused (shaded).
 * - A varying that every vertex gives the same value, which Mesa's linker makes flat, draws on either
 *   core, through a GL context (alike): on the SGX545 with the words of one that differs.
 * - A level or a face is drawn into on either core, in place or through a copy (level_draw), and a
 *   copy between two images skips nothing (copied). A blit of depth alone between buffers that hold
 *   stencil, whose draw the SGX545 refuses, is the CPU's, and no skip. Where the CPU has none, as for
 *   another size, it is skipped once, for the draw's reason.
 * - A screen on any other core is refused.
 *
 * usage: poulsback-gpu-core */
#include "poulsback_context_private.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_public.h"
#include "test_captable.h"
#include "tgsi/tgsi_text.h"
#include <sys/mman.h>
#include <xf86drm.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

#include "test_gl_context.h"

enum poulsback_drm_identity __wrap_poulsback_drm_identify(int fd);
enum poulsback_drm_identity __wrap_poulsback_drm_identify(int fd)
{
    (void)fd;
    return POULSBACK_DRM_NATIVE_UNQUALIFIED;
}

static enum sgx_use_core core; /* the open screen's */
static unsigned takes;
#define TURNS 8u
static unsigned refused_half; /* of the next pair, from 1: the writer has no words for it */
static struct {
    uint32_t ispa, ispb, instructions;
    uint32_t iterations, iteration;   /* how many, and the first's word */
    struct sgx_texture_words texture; /* the first */
} taken[TURNS];                       /* the scene's first draws */
static void take(const struct poulsback_frame_gpu_draw *draw)
{
    CHECK(draw->program->core == core);
    CHECK(!POULSBACK_SELFCHECK || !draw->fragment || draw->fragment->core == core);
    if (takes < ARRAY_SIZE(taken) && draw->fragment) {
        taken[takes].ispa = draw->fragment->isp[0];
        taken[takes].ispb = draw->fragment->isp[1];
        taken[takes].instructions = draw->fragment->instruction_count;
        taken[takes].iterations = draw->fragment->iteration_count;
        taken[takes].iteration = draw->fragment->iteration[0];
        taken[takes].texture = draw->fragment->texture[0];
    }
    takes++;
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
    take(draw);
    const int e = __real_poulsback_frame_draw_gpu(w, shape, draw);
    CHECK(!e);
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
    struct poulsback_frame_gpu_draw halves[2] = {draw[0], draw[1]};
    struct poulsback_frame_fragment fragment;
    take(&draw[0]);
    take(&draw[1]);
    if (refused_half) {
        fragment = *draw[refused_half - 1].fragment;
        fragment.temps = UINT_MAX;
        halves[refused_half - 1].fragment = &fragment;
    }
    const int e = __real_poulsback_frame_draw_gpu_pair(w, shape, halves);
    CHECK(e == (!refused_half ? 0 : refused_half == 1 ? -EOPNOTSUPP : -EPROTO));
    refused_half = 0;
    return e;
}
static struct poulsback_fragment_texture captured; /* unit 0 of the last capture */
int __real_poulsback_context_textures_capture(struct poulsback_context *, mesa_shader_stage,
                                              uint32_t mask, uint32_t boxes,
                                              struct poulsback_fragment_texture *, const char **,
                                              struct poulsback_texture_capture *);
int __wrap_poulsback_context_textures_capture(struct poulsback_context *, mesa_shader_stage,
                                              uint32_t mask, uint32_t boxes,
                                              struct poulsback_fragment_texture *, const char **,
                                              struct poulsback_texture_capture *);
int __wrap_poulsback_context_textures_capture(struct poulsback_context *c, mesa_shader_stage stage,
                                              uint32_t mask, uint32_t boxes,
                                              struct poulsback_fragment_texture *t,
                                              const char **refusal,
                                              struct poulsback_texture_capture *cap)
{
    const int e = __real_poulsback_context_textures_capture(c, stage, mask, boxes, t, refusal, cap);
    if (mask & 1u && !e)
        captured = t[0];
    return e;
}
static unsigned drawn, corners; /* as the metrics count them */
void __real_poulsback_metrics_draws(uint32_t draws, uint32_t vertices);
void __wrap_poulsback_metrics_draws(uint32_t draws, uint32_t vertices);
void __wrap_poulsback_metrics_draws(uint32_t draws, uint32_t vertices)
{
    drawn += draws;
    corners += vertices;
    __real_poulsback_metrics_draws(draws, vertices);
}
static char skipped[128];
static unsigned skips; /* of work: a refused program is none */
void __real_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *why);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip, const char *why);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    snprintf(skipped, sizeof(skipped), "%s", why ? why : "no reason");
    skips += what != POULSBACK_METRICS_PROGRAM;
    __real_poulsback_metrics_skipped(what, why);
}

#define PLAIN_VS                                                                                   \
    "VERT\nDCL IN[0]\nDCL OUT[0], POSITION\nDCL OUT[1], GENERIC[0]\n"                              \
    "MOV OUT[0], IN[0]\nMOV OUT[1], IN[0]\nEND\n"
#define PLANE_VS                                                                                   \
    "VERT\nDCL IN[0]\nDCL OUT[0], POSITION\nDCL OUT[1], GENERIC[0]\nDCL OUT[2], CLIPDIST\n"        \
    "MOV OUT[0], IN[0]\nMOV OUT[1], IN[0]\nMOV OUT[2], IN[0]\nEND\n"
/* ten varyings of one component */
#define TEN(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9)
#define TEN_OUT(i) "DCL OUT[1" #i "], GENERIC[" #i "]\n"
#define TEN_MOV(i) "MOV OUT[1" #i "], IN[0]\n"
#define TEN_IN(i) "DCL IN[" #i "], GENERIC[" #i "], PERSPECTIVE\n"
#define TEN_ADD(i) "ADD TEMP[0], TEMP[0], IN[" #i "].xxxx\n"
#define TEN_VS                                                                                     \
    "VERT\nDCL IN[0]\nDCL OUT[0], POSITION\nDCL OUT[1], CLIPDIST\n" TEN(                           \
        TEN_OUT) "MOV OUT[0], IN[0]\nMOV OUT[1], IN[0]\n" TEN(TEN_MOV) "END\n"
#define TEN_FS                                                                                     \
    "FRAG\n" TEN(TEN_IN) "DCL OUT[0], COLOR\nDCL TEMP[0]\nIMM[0] FLT32 {0, 0, 0, 0}\n"             \
                         "MOV TEMP[0], IMM[0]\n" TEN(TEN_ADD) "MOV OUT[0], TEMP[0]\nEND\n"
#define TEXTURED_VS                                                                                \
    "VERT\nDCL IN[0]\nDCL OUT[0], POSITION\nDCL OUT[1], GENERIC[0]\nDCL SAMP[0]\n"                 \
    "DCL SVIEW[0], 2D, FLOAT\nDCL TEMP[0]\nTXL TEMP[0], IN[0], SAMP[0], 2D\n"                      \
    "MOV OUT[0], IN[0]\nMOV OUT[1], TEMP[0]\nEND\n"
#define PLAIN_FS                                                                                   \
    "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\nMOV OUT[0], IN[0]\nEND\n"
#define TEXTURED_FS                                                                                \
    "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\nDCL SAMP[0]\n"                   \
    "DCL SVIEW[0], 2D, FLOAT\nTEX OUT[0], IN[0], SAMP[0], 2D\nEND\n"
#define READING_FS(target)                                                                         \
    "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\nDCL SAMP[0]\n"                   \
    "DCL SVIEW[0], " target ", FLOAT\nTEX OUT[0], IN[0], SAMP[0], " target "\nEND\n"
#define FLAT_FS "FRAG\nDCL IN[0], GENERIC[0], CONSTANT\nDCL OUT[0], COLOR\nMOV OUT[0], IN[0]\nEND\n"
#define DISCARD_FS                                                                                 \
    "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\nKILL_IF IN[0]\n"                 \
    "MOV OUT[0], IN[0]\nEND\n"

#define DEPTH_FS                                                                                   \
    "FRAG\nDCL IN[0], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\nDCL OUT[1], POSITION\n"          \
    "MOV OUT[0], IN[0]\nMOV OUT[1].z, IN[0].xxxx\nEND\n"

/* a smooth coordinate, and a flat colour in the alpha alone */
#define COLOUR_VS                                                                                  \
    "VERT\nDCL IN[0]\nDCL OUT[0], POSITION\nDCL OUT[1], COLOR\nDCL OUT[2], GENERIC[0]\n"           \
    "MOV OUT[0], IN[0]\nMOV OUT[1], IN[0]\nMOV OUT[2], IN[0]\nEND\n"
#define FLAT_ALPHA_FS                                                                              \
    "FRAG\nDCL IN[0], COLOR, COLOR\nDCL IN[1], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\n"       \
    "IMM[0] FLT32 {0.5, 0, 0, 0}\nMOV OUT[0].xyz, IN[1]\nMUL OUT[0].w, IN[0].wwww, IMM[0].xxxx\n"  \
    "END\n"
/* the colour alone; and what discards by the colour, alone and before a coordinate */
#define COLOUR_FS "FRAG\nDCL IN[0], COLOR, COLOR\nDCL OUT[0], COLOR\nMOV OUT[0], IN[0]\nEND\n"
#define COLOUR_DISCARD_FS                                                                          \
    "FRAG\nDCL IN[0], COLOR, COLOR\nDCL OUT[0], COLOR\nKILL_IF IN[0]\nMOV OUT[0], IN[0]\nEND\n"
#define BOTH_DISCARD_FS                                                                            \
    "FRAG\nDCL IN[0], COLOR, COLOR\nDCL IN[1], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\n"       \
    "KILL_IF IN[0]\nMUL OUT[0], IN[0], IN[1]\nEND\n"
#define FLAT_DISCARD_FS                                                                            \
    "FRAG\nDCL IN[0], GENERIC[0], CONSTANT\nDCL OUT[0], COLOR\nKILL_IF IN[0]\n"                    \
    "MOV OUT[0], IN[0]\nEND\n"
/* the colour times a texel, whole and where the texel does not discard */
#define TEXEL(kill)                                                                                \
    "FRAG\nDCL IN[0], COLOR, COLOR\nDCL IN[1], GENERIC[0], PERSPECTIVE\nDCL OUT[0], COLOR\n"       \
    "DCL SAMP[0]\nDCL SVIEW[0], 2D, FLOAT\nDCL TEMP[0]\nTEX TEMP[0], IN[1], SAMP[0], 2D\n" kill    \
    "MUL OUT[0], IN[0], TEMP[0]\nEND\n"

/* two flat colours beside a smooth coordinate */
#define SIDES_VS                                                                                   \
    "VERT\nDCL IN[0]\nDCL OUT[0], POSITION\nDCL OUT[1], COLOR\nDCL OUT[2], COLOR[1]\n"             \
    "DCL OUT[3], GENERIC[0]\nMOV OUT[0], IN[0]\nMOV OUT[1], IN[0]\nMOV OUT[2], IN[0].yxzw\n"       \
    "MOV OUT[3], IN[0]\nEND\n"
#define SIDES_FS                                                                                      \
    "FRAG\nDCL IN[0], COLOR, COLOR\nDCL IN[1], COLOR[1], COLOR\nDCL IN[2], GENERIC[0], PERSPECTIVE\n" \
    "DCL OUT[0], COLOR\nDCL TEMP[0]\nMUL TEMP[0], IN[0], IN[2]\nADD OUT[0], TEMP[0], IN[1]\nEND\n"

#define SPRITE_FS                                                                                  \
    "FRAG\nDCL IN[0], PCOORD, PERSPECTIVE\nDCL OUT[0], COLOR\nMOV OUT[0], IN[0]\nEND\n"
#define SPRITE_COLOUR_FS                                                                           \
    "FRAG\nDCL IN[0], PCOORD, PERSPECTIVE\nDCL IN[1], COLOR, COLOR\nDCL OUT[0], COLOR\n"           \
    "DCL SAMP[0]\nDCL SVIEW[0], 2D, FLOAT\nDCL TEMP[0]\nTEX TEMP[0], IN[0], SAMP[0], 2D\n"         \
    "MUL OUT[0], TEMP[0], IN[1]\nEND\n"
#define ROUND_FS                                                                                   \
    "FRAG\nDCL IN[0], PCOORD, PERSPECTIVE\nDCL OUT[0], COLOR\nIMM[0] FLT32 {-0.5, 0.25, 0, 0}\n"   \
    "DCL TEMP[0]\nADD TEMP[0].xy, IN[0], IMM[0].xxxx\nDP2 TEMP[0].x, TEMP[0], TEMP[0]\n"           \
    "ADD TEMP[0].x, IMM[0].yyyy, -TEMP[0].xxxx\nKILL_IF TEMP[0].xxxx\nMOV OUT[0], IN[0]\nEND\n"

/* A texture and its sampler, and what the unit is given for it on either core. */
struct read {
    const char *what;
    enum pipe_texture_target target;
    enum pipe_format format, view; /* VIEW: NONE for the texture's own */
    uint16_t width, height, depth;
    uint8_t last_level;
    enum pipe_tex_wrap wrap;
    enum pipe_tex_filter min, mag;
    enum pipe_tex_mipfilter mip;
    bool compare;
    bool rendered; /* it has been a target, so it has no copy */
    bool base;     /* a MAX_LOD of 0, so that GL only magnifies */
    float least;   /* the MIN_LOD */
    float most;    /* the MAX_LOD, 0 for none */
    struct {
        uint8_t kind;            /* 31:29 of the second word */
        bool copy;               /* the words are of a copy */
        bool in_use;             /* USE filters */
        bool taps;               /* USE decodes four nearest taps and filters those */
        uint8_t decode, filters; /* enum sgx535_fs_decode; 13:10 of the first word under LEAST */
    } want[SGX_USE_CORES];
};
/* One triangle, and what makes it more than a plain one. */
struct scene {
    const char *vs, *fs;
    enum pipe_format depth; /* NONE: no depth buffer */
    enum pipe_texture_target target;
    bool texture;   /* the target is a level of a mipmapped texture, which is twiddled */
    bool uncleared; /* over the target's old picture */
    bool offset, plane, scissor, blend;
    bool flat, opaque;       /* GL_FLAT; a target whose alpha nothing reads */
    bool points;             /* its corners as points with coordinates of their own */
    bool query;              /* under an occlusion query */
    bool twice;              /* drawn again after a flush, while the query goes on */
    bool run;                /* two of them in one call */
    bool stencil;            /* a stencil test that writes */
    bool faces;              /* another one for the back */
    bool swap;               /* the frame ends with a swap */
    bool between;            /* drawn before the query begins and after it ends, too */
    bool pair;               /* the front an outline and clockwise: a draw for each face */
    bool dots;               /* the back as points; without PAIR the front, too */
    bool stops;              /* the context, which submits nothing */
    bool over;               /* what TWICE draws is not cleared first */
    bool alpha;              /* a target of A8 */
    bool turns;              /* drawn TURNS times, under a MIN_LOD of 0 and of 1 in turn */
    const struct read *read; /* NULL: 64 x 64 texels, nearest */
};

static void *program(struct pipe_context *p, bool vertex, const char *text)
{
    struct tgsi_token tokens[1024];
    CHECK(tgsi_text_translate(text, tokens, ARRAY_SIZE(tokens)));
    const struct pipe_shader_state s = {.type = PIPE_SHADER_IR_TGSI, .tokens = tokens};
    return vertex ? p->create_vs_state(p, &s) : p->create_fs_state(p, &s);
}
static struct pipe_resource *image(struct pipe_screen *screen, enum pipe_format format,
                                   enum pipe_texture_target target, unsigned last_level,
                                   unsigned bind)
{
    const struct pipe_resource t = {.target = target,
                                    .format = format,
                                    .width0 = 64,
                                    .height0 = 64,
                                    .depth0 = target == PIPE_TEXTURE_3D ? 4 : 1,
                                    .array_size = 1,
                                    .last_level = (uint8_t)last_level,
                                    .bind = bind};
    struct pipe_resource *r = screen->resource_create(screen, &t);
    CHECK(r);
    return r;
}
static struct poulsback_texture_kept kept; /* of the last draw's texture */
static void triangle(struct pipe_context *p, const struct scene *s)
{
    static const struct pipe_draw_start_count_bias parts[2] = {{.count = 3}, {.count = 3}};
    p->draw_vbo(p,
                &(struct pipe_draw_info){.mode = s->points ? MESA_PRIM_POINTS : MESA_PRIM_TRIANGLES,
                                         .instance_count = 1,
                                         .max_index = 2},
                0, NULL, parts, s->run ? 2 : 1);
}
/* Draws S and submits its frame. */
static void draw(struct pipe_context *p, const struct scene *s)
{
    static const float v[3][4] = {{-0.5f, -0.5f, 0, 1}, {0.5f, -0.5f, 0, 1}, {0, 0.5f, 0, 1}};
    static const struct pipe_framebuffer_state none;
    static const union pipe_color_union grey = {{0.5f, 0.5f, 0.5f, 1}};
    struct pipe_screen *screen = p->screen;
    const enum pipe_format format = s->alpha    ? PIPE_FORMAT_A8_UNORM
                                    : s->opaque ? PIPE_FORMAT_B8G8R8X8_UNORM
                                                : PIPE_FORMAT_B8G8R8A8_UNORM;
    struct pipe_resource *colour =
        image(screen, format, s->target ? s->target : PIPE_TEXTURE_2D, s->texture && !s->target,
              PIPE_BIND_RENDER_TARGET |
                  (s->texture || s->alpha ? PIPE_BIND_SAMPLER_VIEW : PIPE_BIND_DISPLAY_TARGET));
    struct pipe_resource *depth =
        s->depth ? image(screen, s->depth, PIPE_TEXTURE_2D, 0, PIPE_BIND_DEPTH_STENCIL) : NULL;
    static const struct read plain_read = {.target = PIPE_TEXTURE_2D,
                                           .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                           .width = 64,
                                           .height = 64,
                                           .depth = 1,
                                           .wrap = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                           .mip = PIPE_TEX_MIPFILTER_NONE};
    const struct read *const t = s->read ? s->read : &plain_read;
    const bool depth_read = util_format_is_depth_or_stencil(t->format);
    const struct pipe_resource template = {.target = t->target,
                                           .format = t->format,
                                           .width0 = t->width,
                                           .height0 = t->height,
                                           .depth0 = t->depth,
                                           .array_size = t->target == PIPE_TEXTURE_CUBE ? 6 : 1,
                                           .last_level = t->last_level,
                                           .bind = PIPE_BIND_SAMPLER_VIEW |
                                                   (depth_read ? PIPE_BIND_DEPTH_STENCIL : 0)};
    struct pipe_resource *texture = screen->resource_create(screen, &template);
    CHECK(texture);
    if (t->rendered)
        poulsback_resource_shadow_disqualify(texture);
    const struct pipe_framebuffer_state fb = {.width = 64,
                                              .height = 64,
                                              .nr_cbufs = 1,
                                              .cbufs[0] = {.texture = colour, .format = format},
                                              .zsbuf = {.texture = depth, .format = s->depth}};
    /* faces of two modes are one draw where the front is counterclockwise (polygon_pair) */
    const struct pipe_rasterizer_state r = {.front_ccw = !s->pair,
                                            .flatshade = s->flat,
                                            .offset_tri = s->offset,
                                            .offset_units = 1,
                                            .offset_scale = 1,
                                            .scissor = s->scissor,
                                            .fill_front = s->pair   ? PIPE_POLYGON_MODE_LINE
                                                          : s->dots ? PIPE_POLYGON_MODE_POINT
                                                                    : PIPE_POLYGON_MODE_FILL,
                                            .fill_back = s->dots ? PIPE_POLYGON_MODE_POINT
                                                                 : PIPE_POLYGON_MODE_FILL,
                                            .clip_plane_enable = s->plane,
                                            .half_pixel_center = 1,
                                            .bottom_edge_rule = 1,
                                            .depth_clip_near = 1,
                                            .depth_clip_far = 1,
                                            .line_width = 1,
                                            .point_quad_rasterization = s->points,
                                            .sprite_coord_enable = s->points ? 1u << 8 : 0,
                                            .point_size = s->points ? 8 : 1};
    const struct pipe_blend_state blend = {
        .rt[0] = {.colormask = PIPE_MASK_RGBA,
                  .blend_enable = s->blend,
                  .rgb_src_factor = PIPE_BLENDFACTOR_SRC_ALPHA,
                  .rgb_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA,
                  .alpha_src_factor = PIPE_BLENDFACTOR_ONE,
                  .alpha_dst_factor = PIPE_BLENDFACTOR_INV_SRC_ALPHA}};
    const struct pipe_depth_stencil_alpha_state z = {
        .depth_enabled = depth != NULL,
        .depth_writemask = depth != NULL,
        .depth_func = PIPE_FUNC_LESS,
        .stencil[0] = {.enabled = s->stencil,
                       .func = PIPE_FUNC_ALWAYS,
                       .zpass_op = PIPE_STENCIL_OP_INCR,
                       .valuemask = 255,
                       .writemask = 255},
        .stencil[1] = {.enabled = s->faces,
                       .func = PIPE_FUNC_ALWAYS,
                       .zpass_op = PIPE_STENCIL_OP_DECR,
                       .valuemask = 255,
                       .writemask = 255}};
    const struct pipe_vertex_element e = {.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                          .src_stride = 16};
    const struct pipe_sampler_state sampler = {
        .wrap_s = t->wrap,
        .wrap_t = t->wrap,
        .wrap_r = t->wrap,
        .min_img_filter = t->min,
        .mag_img_filter = t->mag,
        .min_mip_filter = t->mip,
        .compare_mode = t->compare ? PIPE_TEX_COMPARE_R_TO_TEXTURE : PIPE_TEX_COMPARE_NONE,
        .compare_func = PIPE_FUNC_LEQUAL,
        .min_lod = t->least,
        .max_lod = t->base          ? 0.0f
                   : t->most > 0.0f ? t->most
                                    : 15.0f};
    const struct pipe_sampler_view view = {
        .target = t->target,
        .format = t->view ? t->view : t->format,
        .u.tex = {.last_level = t->last_level, .last_layer = template.array_size - 1u},
        .swizzle_g = PIPE_SWIZZLE_Y,
        .swizzle_b = PIPE_SWIZZLE_Z,
        .swizzle_a = PIPE_SWIZZLE_W};
    struct pipe_sampler_state smaller = sampler;
    smaller.min_lod = 1;
    void *samplers = p->create_sampler_state(p, &sampler), *other;
    other = p->create_sampler_state(p, &smaller);
    struct pipe_sampler_view *views = p->create_sampler_view(p, texture, &view);
    CHECK(samplers && other && views);
    for (unsigned stage = 0; stage < 2; stage++) {
        const mesa_shader_stage at = stage ? MESA_SHADER_FRAGMENT : MESA_SHADER_VERTEX;
        p->bind_sampler_states(p, at, 0, 1, &samplers);
        p->set_sampler_views(p, at, 0, 1, 0, &views);
    }
    void *vs = program(p, true, s->vs ? s->vs : PLAIN_VS);
    void *fs = program(p, false, s->fs ? s->fs : PLAIN_FS);
    CHECK(vs && fs);
    p->bind_blend_state(p, p->create_blend_state(p, &blend));
    p->bind_depth_stencil_alpha_state(p, p->create_depth_stencil_alpha_state(p, &z));
    p->bind_vertex_elements_state(p, p->create_vertex_elements_state(p, 1, &e));
    p->bind_rasterizer_state(p, p->create_rasterizer_state(p, &r));
    p->bind_vs_state(p, vs);
    p->bind_fs_state(p, fs);
    p->set_framebuffer_state(p, &fb);
    p->set_viewport_states(
        p, 0, 1,
        &(struct pipe_viewport_state){.scale = {32, -32, 0.5f},
                                      .translate = {32, 32, 0.5f},
                                      .swizzle_y = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Y,
                                      .swizzle_z = PIPE_VIEWPORT_SWIZZLE_POSITIVE_Z,
                                      .swizzle_w = PIPE_VIEWPORT_SWIZZLE_POSITIVE_W});
    p->set_scissor_states(p, 0, 1, &(struct pipe_scissor_state){8, 8, 24, 24});
    p->set_sample_mask(p, UINT_MAX);
    p->set_stencil_ref(p, (struct pipe_stencil_ref){.ref_value = {1, s->faces ? 2 : 1}});
    p->set_vertex_buffers(p, 1,
                          &(struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = v});
    takes = drawn = corners = 0;
    skipped[0] = 0;
    captable_kernel.submits = captable_kernel.counted = 0;
    if (!s->uncleared)
        p->clear(p,
                 PIPE_CLEAR_COLOR0 | (depth ? PIPE_CLEAR_DEPTH : 0) |
                     (s->depth == PIPE_FORMAT_Z24_UNORM_S8_UINT ? PIPE_CLEAR_STENCIL : 0),
                 PIPE_MASK_RGBA, 0, NULL, &grey, 1.0, 0);
    struct pipe_query *query =
        s->query ? p->create_query(p, PIPE_QUERY_OCCLUSION_COUNTER, 0) : NULL;
    if (s->between)
        triangle(p, s);
    CHECK(!s->query || (query && p->begin_query(p, query)));
    triangle(p, s);
    for (unsigned i = 1; s->turns && i < TURNS; i++) {
        p->bind_sampler_states(p, MESA_SHADER_FRAGMENT, 0, 1, i & 1u ? &other : &samplers);
        triangle(p, s);
    }
    if (s->twice) {
        p->flush(p, NULL, 0);
        if (!s->over)
            p->clear(p, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, NULL, &grey, 1.0, 0);
        triangle(p, s);
    }
    CHECK(!query || p->end_query(p, query) || s->stops);
    if (s->between)
        triangle(p, s);
    if (s->swap) /* as st does */
        p->invalidate_resource(p, depth);
    p->flush(p, NULL, s->swap ? PIPE_FLUSH_END_OF_FRAME : 0);
    if (query)
        p->destroy_query(p, query);
    CHECK(!((const struct poulsback_context *)p)->error == !s->stops);
    if (s->read) /* the context may hold a draw until then */
        kept = ((const struct poulsback_context *)p)->texture_unit[0].kept;
    p->set_framebuffer_state(p, &none);
    for (unsigned stage = 0; stage < 2; stage++)
        p->set_sampler_views(p, stage ? MESA_SHADER_FRAGMENT : MESA_SHADER_VERTEX, 0, 0, 1, NULL);
    pipe_sampler_view_reference(&views, NULL);
    pipe_resource_reference(&texture, NULL);
    pipe_resource_reference(&depth, NULL);
    pipe_resource_reference(&colour, NULL);
}
static void whole(struct pipe_context *p, const struct scene *s)
{
    draw(p, s);
    if (skipped[0] || takes != (s->pair ? 2 : 1))
        fprintf(stderr, "core %d, %u draws, skipped: %s\n", core, takes, skipped);
    CHECK(!skipped[0] && takes == (s->pair ? 2 : 1) && captable_kernel.submits == 1);
}
static void plain(struct pipe_context *p)
{
    whole(p, &(struct scene){0});
}
/* S draws on the SGX535. The SGX545 skips it, naming WHY, and the frame after it is a whole one. */
static void lacking(struct pipe_context *p, const char *why, const struct scene *s)
{
    draw(p, s);
    if (core == SGX_USE_SGX535 ? skipped[0] || !takes : takes || !strstr(skipped, why))
        fprintf(stderr, "core %d, %s: %u draws, skipped: %s\n", core, why, takes, skipped);
    CHECK(core == SGX_USE_SGX535 ? !skipped[0] && takes : !takes && strstr(skipped, why) != NULL);
    plain(p);
}

/* ISPB VISTEST, and ISPA's pass type, depth compare and NO_TAG_WRITE */
#define COUNTS(i) ((taken[i].ispb & 8u) != 0)
#define PASS(i) (taken[i].ispa >> 25 & 7u)
#define DEPTH_FUNC(i) (taken[i].ispa >> 22 & 7u)
#define UNTAGGED(i) ((taken[i].ispa >> 21 & 1u) != 0)
#define OFFSET(i) ((taken[i].ispb >> 23 & 1u) != 0) /* SGX545's */
/* What discards from draw AT on, in PASS: one counted draw, or an object that counts and a draw that
 * does not. */
static void counts_once(unsigned at, unsigned pass)
{
    if (core == SGX_USE_SGX535) {
        CHECK(COUNTS(at) && PASS(at));
        return;
    }
    CHECK(COUNTS(at) && !PASS(at) && UNTAGGED(at) && !taken[at].instructions);
    CHECK(!COUNTS(at + 1) && PASS(at + 1) == pass && !UNTAGGED(at + 1) &&
          taken[at + 1].instructions);
}
/* The SGX545's depth word and whether its stencil bases are given, for a frame of 64 pixels a row. */
static bool planes(uint32_t word, bool stencil)
{
    const uint32_t enable = stencil ? 0x80000000u : 0;
    if (core == SGX_USE_SGX535)
        return true;
    const bool as = captable_raster(0x480) == (0x100008u | word) &&
                    captable_raster(0x48c) == enable && captable_raster(0x490) == enable;
    if (!as)
        fprintf(stderr, "0x480 0x%x (0x%x), 0x48c 0x%x, 0x490 0x%x\n", captable_raster(0x480),
                0x100008u | word, captable_raster(0x48c), captable_raster(0x490));
    return as;
}
/* What discards and blends: a triangle in a pass of its own on either core, which reads the target
 * in its last phase; with a depth and stencil test, and counted, too. A point has pass 5 on the
 * SGX545, as without the blend. */
static void blended(struct pipe_context *p)
{
    struct scene s = {.fs = DISCARD_FS, .blend = true};
    whole(p, &s);
    CHECK(PASS(0) == 2 && !UNTAGGED(0) && taken[0].instructions);
    s.depth = PIPE_FORMAT_Z24_UNORM_S8_UINT, s.stencil = true;
    whole(p, &s);
    CHECK(PASS(0) == 2 && !UNTAGGED(0));
    s.query = true;
    draw(p, &s);
    CHECK(!skipped[0] && captable_kernel.submits == 1);
    counts_once(0, 2);
    s = (struct scene){.fs = DISCARD_FS, .blend = true, .points = true};
    whole(p, &s);
    CHECK(PASS(0) == (core == SGX_USE_SGX535 ? 2 : 5));
}
/* A program that writes the depth has pass 5, whatever else it does. What counts for it does not
 * know that depth, so it takes every one. */
static void own_depths(struct pipe_context *p)
{
    struct scene s = {.fs = DEPTH_FS, .depth = PIPE_FORMAT_Z24_UNORM_S8_UINT};
    for (unsigned i = 0; i < 8; i++) {
        s.blend = i & 1u, s.stencil = i & 2u, s.points = i & 4u;
        whole(p, &s);
        CHECK(PASS(0) == 5 && !UNTAGGED(0) && DEPTH_FUNC(0) == PIPE_FUNC_LESS);
    }
    s.points = false, s.query = true;
    draw(p, &s);
    CHECK(!skipped[0] && captable_kernel.submits == 1);
    counts_once(0, 5);
    CHECK(DEPTH_FUNC(0) == (core == SGX_USE_SGX535 ? PIPE_FUNC_LESS : PIPE_FUNC_ALWAYS));
    lacking(p, "a written depth with a polygon mode",
            &(struct scene){.fs = DEPTH_FS, .pair = true});
}
static void depths(struct pipe_context *p)
{
    enum { LOAD = 0x4002, STORE = 0x40004, LOAD_STENCIL = 0x2000, STORE_STENCIL = 0x20000 };
    static const enum pipe_format plain[] = {PIPE_FORMAT_Z24X8_UNORM, PIPE_FORMAT_Z16_UNORM};
    const enum pipe_format both = PIPE_FORMAT_Z24_UNORM_S8_UINT;
    for (unsigned i = 0; i < ARRAY_SIZE(plain); i++) {
        whole(p, &(struct scene){.depth = plain[i], .swap = true});
        CHECK(planes(0, false));
        whole(p, &(struct scene){.depth = plain[i]});
        CHECK(planes(STORE, false));
        draw(p, &(struct scene){.depth = plain[i], .twice = true});
        CHECK(!skipped[0] && takes == 2 && captable_kernel.submits == 2);
        CHECK(planes(LOAD | STORE, false));
    }
    whole(p, &(struct scene){.depth = both, .stencil = true, .swap = true});
    CHECK(planes(0, true));
    whole(p, &(struct scene){.depth = both, .stencil = true});
    CHECK(planes(STORE | STORE_STENCIL, true));
    draw(p, &(struct scene){.depth = both, .stencil = true, .twice = true});
    CHECK(!skipped[0] && takes == 2 && captable_kernel.submits == 2);
    CHECK(planes(LOAD | STORE | LOAD_STENCIL | STORE_STENCIL, true));
    /* the picture goes on, too */
    draw(p, &(struct scene){.depth = both, .stencil = true, .twice = true, .over = true});
    CHECK(!skipped[0] && takes == 2 && captable_kernel.submits == 2);
    CHECK(planes(LOAD | STORE | LOAD_STENCIL | STORE_STENCIL, true));
    CHECK(captable_raster(0x414) == 0xf0100 || core == SGX_USE_SGX535);
    struct scene faces = {.depth = both, .fs = DISCARD_FS, .stencil = true, .faces = true};
    draw(p, &faces);
    CHECK(!skipped[0] && takes == 2 && captable_kernel.submits == 1);
    faces.query = true;
    lacking(p, "a stencil for each face under an occlusion query", &faces);
}
/* The CPU sees D24S8 words, or 16-bit depth, whatever the planes hold. */
static void mapped(struct pipe_context *p, enum pipe_format format)
{
    const struct pipe_box box = {.x = 3, .y = 2, .width = 4, .height = 1, .depth = 1};
    const bool stencil = format == PIPE_FORMAT_Z24_UNORM_S8_UINT;
    struct poulsback_context *c = (struct poulsback_context *)p;
    struct pipe_resource *r = image(p->screen, format, PIPE_TEXTURE_2D, 0, PIPE_BIND_DEPTH_STENCIL);
    struct poulsback_ws_depth *depth = NULL;
    uint32_t handle;
    uint64_t va;
    CHECK(!poulsback_resource_depth_acquire(r, c->render, &depth));
    CHECK(!poulsback_ws_depth_gpu(depth, &handle, &va));
    struct poulsback_bo_info bo = {.abi = POULSBACK_BO_ABI, .handle = handle};
    CHECK(!drmIoctl(captable_device(), DRM_IOCTL_PB_BO_INFO, &bo));
    /* depth, and on the SGX545 the stencil plane alone if there is one */
    CHECK(bo.size == 64 * 64 * 4 + (core == SGX_USE_SGX545 && stencil ? 4096 : 0));
    uint32_t *planes = mmap(NULL, bo.size, PROT_READ | PROT_WRITE, MAP_SHARED, captable_device(),
                            (off_t)bo.mmap_offset);
    CHECK(planes != MAP_FAILED);
    memset(planes, 0, bo.size);
    struct pipe_transfer *t;
    uint32_t *words = p->texture_map(p, r, 0, PIPE_MAP_WRITE, &box, &t);
    CHECK(words);
    const uint32_t written[4] = {0, 0x5a800000, 0x01000001, 0xffffffff};
    memcpy(words, written, sizeof(written));
    p->texture_unmap(p, t);
    if (core == SGX_USE_SGX545) {
        float *z = (float *)planes + 2 * 64 + 3;
        const uint8_t *s = (const uint8_t *)planes + 64 * 64 * 4 + 2 * 64 + 3;
        CHECK(!z[-1] && !z[0] && z[1] == (float)(0x800000 / 16777215.0) && z[2] > 0 && z[3] == 1);
        CHECK(!stencil || (!s[-1] && !s[0] && s[1] == 0x5a && s[2] == 1 && s[3] == 0xff && !s[4]));
        z[1] = 0.3f; /* no 24-bit value */
        z[2] = -1.0f;
    }
    words = p->texture_map(p, r, 0, PIPE_MAP_READ | PIPE_MAP_WRITE, &box, &t);
    CHECK(words);
    const uint32_t stencils = core == SGX_USE_SGX535 || stencil ? 0xff000000 : 0;
    CHECK(words[3] == (0xffffff | stencils));
    if (core == SGX_USE_SGX545)
        CHECK((words[1] & 0xffffff) == 5033165 && !(words[2] & 0xffffff));
    words[1] ^= 0xff000000; /* the stencil alone */
    words[3] = 0x800000;
    p->texture_unmap(p, t);
    if (core == SGX_USE_SGX545) {
        const float *z = (const float *)planes + 2 * 64 + 3;
        const uint8_t *s = (const uint8_t *)planes + 64 * 64 * 4 + 2 * 64 + 3;
        CHECK(z[1] == 0.3f && z[2] == -1.0f && z[3] == (float)(0x800000 / 16777215.0) && !z[4]);
        CHECK(!stencil || (s[1] == (0x5a ^ 0xff) && s[2] == 1 && !s[3]));
    }
    CHECK(!munmap(planes, bo.size));
    poulsback_ws_depth_unref(depth);
    pipe_resource_reference(&r, NULL);
}
static __typeof__(((struct pipe_context *)NULL)->texture_map) mapped_by;
static unsigned written_as; /* the usage of the last map for writing */
static void *watched_map(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                         unsigned usage, const struct pipe_box *box, struct pipe_transfer **t)
{
    if (usage & PIPE_MAP_WRITE)
        written_as = usage;
    return mapped_by(p, r, level, usage, box, t);
}
/* A blit of depth alone between two buffers, whose draw the SGX545 refuses, or of stencil: the CPU
 * copies that part of the words inside the box and the scissor and leaves the rest. Its map
 * asks for the old words. A window's side of the blit is the other way up. The fake GPU draws
 * nothing. */
static void part_blit(struct pipe_context *p, unsigned mask)
{
    enum { X = 9, Y = 2, W = 33, H = 20, FROM_X = 5, FROM_Y = 7, SIDE = 64 };
    static const struct pipe_scissor_state cut = {.minx = 12, .miny = 0, .maxx = 40, .maxy = 15},
                                           edge = {.maxx = SIDE, .maxy = SIDE},
                                           nothing = {.minx = 50, .maxx = 60, .maxy = SIDE};
    static const struct {
        bool flip_x, flip_y;
        const struct pipe_scissor_state *scissor;
        int x;            /* the destination's, X unless given */
        bool x8, both_x8; /* the destination alone, or the source too */
        bool scaled, blended, conditional, windowed, refused;
    } table[] = {{0},
                 {.both_x8 = true},
                 {.flip_y = true},
                 {.flip_x = true},
                 {.scissor = &cut},
                 {.flip_x = true, .flip_y = true, .scissor = &cut},
                 {.x = 50, .scissor = &edge},
                 {.x = 50, .flip_x = true, .scissor = &edge},
                 {.scissor = &nothing},
                 {.x8 = true, .flip_y = true},
                 {.both_x8 = true, .flip_y = true},
                 {.x = 50, .refused = true},
                 {.scaled = true, .refused = true},
                 {.blended = true, .refused = true},
                 {.conditional = true, .refused = true},
                 {.windowed = true, .refused = true}};
    const uint32_t moved = mask == PIPE_MASK_Z ? 0x00ffffff : 0xff000000,
                   word[2] = {0x5a123456, 0xc3654321};
    struct pipe_box all;
    u_box_2d(0, 0, SIDE, SIDE, &all);
    for (unsigned i = 0; i < ARRAY_SIZE(table); i++) {
        const bool both_x8 = table[i].both_x8, x8 = table[i].x8 || both_x8,
                   flip_x = table[i].flip_x, flip_y = table[i].flip_y,
                   refused = table[i].refused || (x8 && mask == PIPE_MASK_S);
        const struct pipe_scissor_state *const s = table[i].scissor;
        const int at = table[i].x ? table[i].x : X;
        struct pipe_blit_info b = {.mask = mask,
                                   .filter = PIPE_TEX_FILTER_NEAREST,
                                   .scissor_enable = s != NULL,
                                   .render_condition_enable = table[i].conditional,
                                   .num_window_rectangles = table[i].windowed,
                                   .alpha_blend = table[i].blended};
        struct pipe_resource *r[2];
        struct pipe_transfer *t;
        if (s)
            b.scissor = *s;
        u_box_2d(FROM_X + (flip_x ? W : 0), FROM_Y + (flip_y ? H : 0), flip_x ? -W : W,
                 flip_y ? -H : H, &b.src.box);
        u_box_2d(at, Y, W, H + table[i].scaled, &b.dst.box);
        for (unsigned k = 0; k < 2; k++) {
            r[k] =
                image(p->screen,
                      (k ? x8 : both_x8) ? PIPE_FORMAT_Z24X8_UNORM : PIPE_FORMAT_Z24_UNORM_S8_UINT,
                      PIPE_TEXTURE_2D, 0, PIPE_BIND_DEPTH_STENCIL);
            uint32_t *words = p->texture_map(p, r[k], 0, PIPE_MAP_WRITE, &all, &t);
            CHECK(words);
            for (unsigned n = 0; n < SIDE * SIDE; n++)
                words[n] = word[k] + n * 0x01000001;
            p->texture_unmap(p, t);
        }
        b.src.resource = r[0], b.dst.resource = r[1];
        b.src.format = r[0]->format, b.dst.format = r[1]->format;
        skipped[0] = 0, skips = 0;
        mapped_by = p->texture_map, p->texture_map = watched_map, written_as = 0;
        p->blit(p, &b);
        p->texture_map = mapped_by;
        /* all but a plain copy is drawn, by a program that writes depth */
        if (mask == PIPE_MASK_Z && i > 1) {
            CHECK(!skips && !written_as && !((const struct poulsback_context *)p)->error);
            pipe_resource_reference(&r[0], NULL);
            pipe_resource_reference(&r[1], NULL);
            continue;
        }
        CHECK(skips == refused && !((const struct poulsback_context *)p)->error);
        const bool whole_words = both_x8 && mask == PIPE_MASK_Z;
        CHECK(refused || written_as == (s == &nothing ? 0u
                                        : whole_words ? PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE
                                                      : PIPE_MAP_WRITE | PIPE_MAP_READ));
        const uint32_t *words = p->texture_map(p, r[1], 0, PIPE_MAP_READ, &all, &t);
        CHECK(words);
        unsigned wrong = 0;
        for (int n = 0; n < SIDE * SIDE; n++) {
            const int x = n % SIDE, y = n / SIDE, u = x - at, v = y - Y;
            const bool in = !refused && u >= 0 && u < W && v >= 0 && v < H &&
                            (!s || (x >= s->minx && x < s->maxx && y >= s->miny && y < s->maxy));
            const int source =
                (FROM_Y + (flip_y ? H - 1 - v : v)) * SIDE + FROM_X + (flip_x ? W - 1 - u : u);
            const uint32_t from = word[0] + (uint32_t)source * 0x01000001,
                           old = word[1] + (uint32_t)n * 0x01000001,
                           want = in ? (from & moved) | (old & ~moved) : old;
            wrong += ((words[n] ^ want) & (x8 ? 0x00ffffff : UINT32_MAX)) != 0;
        }
        if (wrong)
            fprintf(stderr, "core %d, mask %x, blit %u: %u words wrong\n", core, mask, i, wrong);
        CHECK(!wrong);
        p->texture_unmap(p, t);
        pipe_resource_reference(&r[0], NULL);
        pipe_resource_reference(&r[1], NULL);
    }
}
static void counted(struct pipe_context *p)
{
    whole(p, &(struct scene){.query = true});
    CHECK(COUNTS(0) && !UNTAGGED(0) && captable_kernel.counted == 1);
    const unsigned objects = core == SGX_USE_SGX535 ? 1 : 2;
    draw(p, &(struct scene){.fs = DISCARD_FS, .query = true});
    CHECK(!skipped[0] && captable_kernel.submits == 1 && takes == objects);
    CHECK(drawn == 1 && corners == 3); /* what counts is not a draw of the program's */
    counts_once(0, 4);
    draw(p, &(struct scene){.fs = DISCARD_FS, .query = true, .twice = true});
    CHECK(!skipped[0] && captable_kernel.submits == 2 && takes == 2 * objects);
    CHECK(captable_kernel.counted == 2);
    counts_once(0, 4);
    counts_once(objects, 4);
    draw(p, &(struct scene){.fs = DISCARD_FS, .query = true, .offset = true});
    CHECK(!skipped[0] && captable_kernel.submits == 1 && takes == objects);
    counts_once(0, 4);
    CHECK(core == SGX_USE_SGX535 || (OFFSET(0) && OFFSET(1) && captable_raster(0x41c) == 64 &&
                                     captable_raster(0x420) == fui(1.0f)));
    /* a call's draws are one on the SGX535; on the SGX545 each follows what counts for it */
    draw(p, &(struct scene){.fs = DISCARD_FS, .query = true, .run = true});
    CHECK(!skipped[0] && captable_kernel.submits == 1 && corners == 6);
    CHECK(takes == (core == SGX_USE_SGX535 ? 1 : 4));
    counts_once(0, 4);
    if (core == SGX_USE_SGX545)
        counts_once(2, 4);
    draw(p, &(struct scene){.fs = DISCARD_FS, .query = true, .between = true});
    CHECK(!skipped[0] && captable_kernel.submits == 1 && takes == 2 + objects);
    CHECK(captable_kernel.counted == 1 && !COUNTS(0) && !COUNTS(1 + objects));
    counts_once(1, 4);
    draw(p, &(struct scene){.fs = DISCARD_FS, .points = true, .query = true});
    CHECK(!skipped[0] && captable_kernel.submits == 1 && takes == objects && drawn == 1);
    counts_once(0, 5);
    /* the same draw without the query has nothing beside it */
    whole(p, &(struct scene){.fs = DISCARD_FS});
    CHECK(!COUNTS(0));
    if (core == SGX_USE_SGX545) {
        /* what counts is refused: the frame goes on without the draw */
        refused_half = 1;
        draw(p, &(struct scene){.fs = DISCARD_FS, .query = true});
        CHECK(!refused_half && strstr(skipped, "the frame writer's refusal") != NULL);
        CHECK(!drawn && captable_kernel.submits == 1 && !captable_kernel.counted);
        plain(p);
    }
}
/* GL_FLAT reaches the colours alone: programs with a colour, a coordinate, both or a texel draw in a
 * smooth and in a flat draw, alone, counted, with outlines and with points. */
static void shaded(struct pipe_context *p)
{
    static const struct {
        const char *vs, *fs, *discard;
    } inputs[] = {{PLAIN_VS, PLAIN_FS, DISCARD_FS},
                  {COLOUR_VS, PLAIN_FS, DISCARD_FS}, /* a colour that nothing reads */
                  {COLOUR_VS, COLOUR_FS, COLOUR_DISCARD_FS},
                  {COLOUR_VS, FLAT_ALPHA_FS, BOTH_DISCARD_FS},
                  {COLOUR_VS, TEXEL(""), TEXEL("KILL_IF TEMP[0]\n")}};
    for (unsigned i = 0; i < 2 * ARRAY_SIZE(inputs); i++) {
        const char *const vs = inputs[i / 2].vs;
        const char *const fs = inputs[i / 2].fs, *const discard = inputs[i / 2].discard;
        const bool flat = i & 1;
        whole(p, &(struct scene){.vs = vs, .fs = fs, .flat = flat});
        whole(p, &(struct scene){.vs = vs, .fs = discard, .flat = flat});
        whole(p, &(struct scene){.vs = vs, .fs = fs, .flat = flat, .dots = true});
        whole(p, &(struct scene){.vs = vs, .fs = fs, .flat = flat, .pair = true});
        whole(p, &(struct scene){.vs = vs, .fs = fs, .flat = flat, .pair = true, .dots = true});
        draw(p, &(struct scene){.vs = vs, .fs = discard, .flat = flat, .query = true});
        CHECK(!skipped[0] && captable_kernel.submits == 1 && drawn == 1);
        counts_once(0, 4);
    }
    whole(p, &(struct scene){.vs = COLOUR_VS, .fs = FLAT_FS, .flat = true});
    draw(p, &(struct scene){.vs = COLOUR_VS, .fs = FLAT_DISCARD_FS, .flat = true, .query = true});
    CHECK(!skipped[0] && captable_kernel.submits == 1 && drawn == 1);
    counts_once(0, 4);
}
/* What counts is in the frame when the draw behind it is refused: the context stops. */
static void counted_alone(struct pipe_screen *screen)
{
    struct pipe_context *p = screen->context_create(screen, NULL, 0);
    CHECK(p);
    refused_half = 2;
    draw(p, &(struct scene){.fs = DISCARD_FS, .query = true, .stops = true});
    CHECK(!refused_half && !drawn && !captable_kernel.submits);
    p->destroy(p);
}

/* A copy of a whole image of X's, one upside down, or one into a quarter of the target: another
 * image of X's, or with LEVELS the first level of a texture, which is twiddled. */
enum copy { WHOLE, FLIPPED, SMALLER, COPIES };
static void copied(struct pipe_context *p, bool levels, enum copy how)
{
    enum { SIDE = 64 };
    const bool smaller = how == SMALLER;
    struct pipe_resource *r[2];
    struct pipe_transfer *t;
    struct pipe_blit_info b = {.mask = PIPE_MASK_RGBA, .filter = PIPE_TEX_FILTER_NEAREST};
    u_box_2d(0, 0, SIDE, SIDE, &b.src.box);
    b.dst.box = b.src.box;
    if (smaller)
        b.dst.box.width = b.dst.box.height = SIDE / 2;
    for (unsigned i = 0; i < 2; i++) {
        const bool level = i && levels;
        r[i] = image(p->screen, PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_TEXTURE_2D, level,
                     PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW |
                         (level ? 0 : PIPE_BIND_SHARED));
        uint8_t *map = p->texture_map(p, r[i], 0, PIPE_MAP_WRITE, &b.src.box, &t);
        CHECK(map);
        for (unsigned y = 0; y < SIDE; y++)
            memset(map + y * t->stride, i ? 0 : 1 + (int)y, 4u * SIDE);
        p->texture_unmap(p, t);
    }
    b.src.resource = r[0], b.dst.resource = r[1];
    b.src.format = b.dst.format = PIPE_FORMAT_B8G8R8A8_UNORM;
    if (how == FLIPPED)
        b.src.box.y = SIDE, b.src.box.height = -SIDE;
    const struct poulsback_context *c = (const struct poulsback_context *)p;
    const unsigned counted = c->skipped;
    skipped[0] = 0, skips = 0;
    p->blit(p, &b);
    p->flush(p, NULL, 0);
    CHECK(!c->error && c->skipped == counted);
    CHECK(!skips);
    pipe_resource_reference(&r[0], NULL);
    pipe_resource_reference(&r[1], NULL);
}
/* S draws on either core. */
static void either(struct pipe_context *p, const char *what, const struct scene *s)
{
    draw(p, s);
    if (skipped[0] || !takes)
        fprintf(stderr, "core %d, %s: %u draws, skipped: %s\n", core, what, takes, skipped);
    CHECK(!skipped[0] && takes);
}

/* Each core's own way to a texture: the SGX545 reads any size as it is, but rows with one filter
 * and at one level, and decodes sRGB in USE. */
enum { ROWS = 3, OWN_ROWS = 6, TWIDDLED = 0, VOLUME = 1, CUBE = 2 };
static void reads(struct pipe_context *p)
{
    enum { MAG_LINEAR = 4, BOTH_LINEAR = 5 }; /* two filters, 13:10 of the first word */
#define BGRA .target = PIPE_TEXTURE_2D, .format = PIPE_FORMAT_B8G8R8A8_UNORM, .depth = 1
#define EDGE .wrap = PIPE_TEX_WRAP_CLAMP_TO_EDGE
#define REPEAT .wrap = PIPE_TEX_WRAP_REPEAT
#define LINEAR .min = PIPE_TEX_FILTER_LINEAR, .mag = PIPE_TEX_FILTER_LINEAR
#define TWO .min = PIPE_TEX_FILTER_NEAREST, .mag = PIPE_TEX_FILTER_LINEAR
#define ONE_LEVEL .mip = PIPE_TEX_MIPFILTER_NONE
#define LEVELS(n) .last_level = (n), .mip = PIPE_TEX_MIPFILTER_LINEAR
    static const struct read table[] = {
        {"rows", BGRA, EDGE, ONE_LEVEL, LINEAR, .width = 48, .height = 20,
         .want = {{ROWS}, {OWN_ROWS}}},
        {"rows under two filters", BGRA, EDGE, ONE_LEVEL, TWO, .width = 48, .height = 20,
         .want = {{ROWS}, {TWIDDLED, .copy = true}}},
        {"rows under two filters, rendered", BGRA, EDGE, ONE_LEVEL, TWO, .width = 48, .height = 20,
         .rendered = true, .want = {{ROWS}, {OWN_ROWS, .in_use = true}}},
        {"rows repeated", BGRA, REPEAT, ONE_LEVEL, LINEAR, .width = 48, .height = 20,
         .want = {{ROWS, .copy = true}, {TWIDDLED, .copy = true}}},
        {"power-of-two rows repeated", BGRA, REPEAT, ONE_LEVEL, LINEAR, .width = 64, .height = 32,
         .want = {{TWIDDLED, .copy = true}, {TWIDDLED, .copy = true}}},
        {"levels of any size", BGRA, REPEAT, LEVELS(5), LINEAR, .width = 48, .height = 20,
         .want = {{TWIDDLED, .copy = true}, {TWIDDLED}}},
        {"a small texture", REPEAT, ONE_LEVEL, TWO, .target = PIPE_TEXTURE_2D,
         .format = PIPE_FORMAT_L8_UNORM, .width = 9, .height = 5, .depth = 1,
         .want = {{ROWS, .in_use = true}, {TWIDDLED}}},
        {"blocks of any size", EDGE, ONE_LEVEL, LINEAR, .target = PIPE_TEXTURE_2D,
         .format = PIPE_FORMAT_DXT1_RGBA, .width = 20, .height = 12, .depth = 1,
         .want = {{ROWS}, {TWIDDLED}}},
        {"a cube of any size", EDGE, ONE_LEVEL, .target = PIPE_TEXTURE_CUBE,
         .format = PIPE_FORMAT_B8G8R8A8_UNORM, .width = 24, .height = 24, .depth = 1,
         .want = {{CUBE}, {CUBE}}},
        {"a volume of any size", REPEAT, ONE_LEVEL, LINEAR, .target = PIPE_TEXTURE_3D,
         .format = PIPE_FORMAT_B8G8R8A8_UNORM, .width = 12, .height = 10, .depth = 6,
         .want = {{VOLUME, .in_use = true}, {VOLUME}}},
        {"a volume that GL only magnifies", REPEAT, TWO, .target = PIPE_TEXTURE_3D,
         .format = PIPE_FORMAT_B8G8R8A8_UNORM, .width = 12, .height = 10, .depth = 6,
         .last_level = 3, .mip = PIPE_TEX_MIPFILTER_NEAREST, .base = true,
         .want = {{VOLUME, .in_use = true}, {VOLUME}}},
        {"sRGB levels", REPEAT, LEVELS(6), LINEAR, .target = PIPE_TEXTURE_2D,
         .format = PIPE_FORMAT_B8G8R8A8_SRGB, .width = 64, .height = 64, .depth = 1,
         .want = {{TWIDDLED}, {TWIDDLED, .decode = SGX535_FS_DECODE_ALWAYS}}},
        {"one sRGB level", EDGE, ONE_LEVEL, LINEAR, .target = PIPE_TEXTURE_2D,
         .format = PIPE_FORMAT_B8G8R8A8_SRGB, .width = 48, .height = 20, .depth = 1,
         .want = {{ROWS, .taps = true, .decode = SGX535_FS_DECODE_DEPENDENT},
                  {TWIDDLED, .taps = true, .decode = SGX535_FS_DECODE_ALWAYS}}},
        {"compressed sRGB from a level of 0.75 on", EDGE, TWO, .target = PIPE_TEXTURE_CUBE,
         .format = PIPE_FORMAT_DXT1_SRGBA, .width = 32, .height = 32, .depth = 1, .last_level = 5,
         .mip = PIPE_TEX_MIPFILTER_NEAREST, .least = 0.75f,
         .want = {{CUBE, .decode = SGX535_FS_DECODE_ALWAYS},
                  {CUBE, .decode = SGX535_FS_DECODE_ALWAYS, .filters = MAG_LINEAR}}},
    };
    unsigned wrong = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(table); i++) {
        const struct read *const r = &table[i];
        const bool srgb = util_format_is_srgb(r->format), own = core == SGX_USE_SGX545;
        const struct scene s = {.read = r,
                                .fs = r->target == PIPE_TEXTURE_CUBE ? READING_FS("CUBE")
                                      : r->target == PIPE_TEXTURE_3D ? READING_FS("3D")
                                                                     : TEXTURED_FS};
        either(p, r->what, &s);
        const struct poulsback_fragment_texture *const t = &kept.t;
        const uint32_t kind = t->words.word[1] >> 29;
        const bool as_wanted =
            kind == r->want[core].kind && kept.shadow == r->want[core].copy &&
            t->form.linear == r->want[core].in_use &&
            /* nothing is padded there, so no read is mapped into a part of what is stored */
            (!own || ((!t->form.padded_cube || t->form.padded_cube == SGX535_FS_PADDED_POT_CHAIN) &&
                      !t->form.padded_volume && !t->lod_rebase)) &&
            (!own || !r->base || (t->words.word[0] >> 10 & 15u) == BOTH_LINEAR) &&
            (t->words.word[0] >> 27 & 1u) == (srgb && !own) &&
            (r->least == 0.0f || (t->words.word[0] >> 10 & 15u) == r->want[core].filters) &&
            t->form.decode == r->want[core].decode && t->form.decode_linear == r->want[core].taps;
        if (!as_wanted)
            fprintf(
                stderr, "core %d, %s: kind %u, copy %d, filtered in USE %u, decode %u, word %08x\n",
                core, r->what, kind, kept.shadow, t->form.linear, t->form.decode, t->words.word[0]);
        wrong += !as_wanted;
    }
    CHECK(!wrong);
}

/* USE filters and compares depth, on either core. A buffer of one level is read as its frame stored
 * it, on the SGX545 as floats; the levels of a mipmapped one are D24S8 words. */
static void depth_reads(struct pipe_context *p)
{
    static const enum pipe_format formats[] = {PIPE_FORMAT_Z16_UNORM, PIPE_FORMAT_Z24X8_UNORM,
                                               PIPE_FORMAT_Z24_UNORM_S8_UINT};
    static const struct {
        const char *what, *vs, *fs;
    } programs[] = {{"a depth compare", NULL, READING_FS("SHADOW2D")},
                    {"depth as a colour", NULL, TEXTURED_FS},
                    {"depth in a vertex", TEXTURED_VS, NULL}};
    static const enum pipe_tex_wrap wraps[] = {PIPE_TEX_WRAP_CLAMP_TO_EDGE, PIPE_TEX_WRAP_REPEAT,
                                               PIPE_TEX_WRAP_CLAMP_TO_BORDER};
    static const enum pipe_tex_filter filters[] = {PIPE_TEX_FILTER_NEAREST, PIPE_TEX_FILTER_LINEAR};
    for (unsigned i = 0; i < 2 * 4 * 3 * 3 * 3; i++) {
        const bool levels = i & 1, min = i & 2, mag = i & 4;
        const unsigned at = i / 8 % 3;
        const struct read depth = {.target = PIPE_TEXTURE_2D,
                                   .format = formats[i / 24 % 3],
                                   .width = 48,
                                   .height = 20,
                                   .depth = 1,
                                   .compare = !at,
                                   .last_level = levels ? 2 : 0,
                                   .wrap = wraps[i / 72],
                                   .min = filters[min],
                                   .mag = filters[mag],
                                   ONE_LEVEL};
        const bool floats = core == SGX_USE_SGX545 && !levels;
        const struct poulsback_fragment_texture *const t = &captured;
        either(p, programs[at].what,
               &(struct scene){.read = &depth, .vs = programs[at].vs, .fs = programs[at].fs});
        CHECK(t->form.result == (floats ? SGX535_FS_RESULT_F32 : SGX535_FS_RESULT_D24S8));
        CHECK(levels || (t->words.word[1] >> 29 == (floats ? OWN_ROWS : ROWS) &&
                         sgx535_texture_words_format(&t->words) ==
                             (floats ? SGX535_TEXFORMAT_F32 : SGX535_TEXFORMAT_B8G8R8A8) &&
                         t->form.linear == (min || mag) && t->width == 48 && t->height == 20));
    }
}

/* A draw's vertices are looked at for a repeat that the unit does not do: on an SGX545 for a texture
 * without the copy that it wraps. */
static void repeats_in_the_box(struct pipe_context *p)
{
    const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                    .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                    .width0 = 48,
                                    .height0 = 20,
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .bind = PIPE_BIND_SAMPLER_VIEW};
    struct pipe_resource *r = p->screen->resource_create(p->screen, &t);
    const struct poulsback_sampler_binding b = {
        .sampler = {.wrap_s = PIPE_TEX_WRAP_REPEAT,
                    .wrap_t = PIPE_TEX_WRAP_REPEAT,
                    .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                    .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                    .min_mip_filter = PIPE_TEX_MIPFILTER_NONE},
        .target = t.target,
        .format = t.format,
        .resource = r};
    uint32_t w = 0, h = 0;
    CHECK(r && poulsback_context_box_texture(&b, &w, &h) == (core == SGX_USE_SGX535));
    poulsback_resource_shadow_disqualify(r);
    CHECK(poulsback_context_box_texture(&b, &w, &h) && w == 48 && h == 20);
    pipe_resource_reference(&r, NULL);
}

/* A LINEAR read of level 0 takes the coordinate bias of an axis that is not a power of two, of one
 * level as of a chain, however the core stores such a size: in rows on the SGX535, in tiles on the
 * SGX545. Under a mip filter, or a wrap that is the unit's own, it takes none. */
static void centres(struct pipe_context *p)
{
    static const enum pipe_format formats[] = {
        PIPE_FORMAT_L8_UNORM,       PIPE_FORMAT_I8_UNORM,      PIPE_FORMAT_L8A8_UNORM,
        PIPE_FORMAT_A8_UNORM,       PIPE_FORMAT_R8_UNORM,      PIPE_FORMAT_R8G8_UNORM,
        PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_B8G8R8X8_UNORM};
    for (unsigned i = 0; i < 4 * ARRAY_SIZE(formats); i++) {
        const bool square = i & 1, chain = i & 2;
        const enum pipe_format format = formats[i / 4];
        const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                        .format = format,
                                        .width0 = square ? 128 : 160,
                                        .height0 = square ? 128 : 120,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .last_level = chain ? 7 : 0,
                                        .bind = PIPE_BIND_SAMPLER_VIEW};
        struct pipe_resource *r = p->screen->resource_create(p->screen, &t);
        struct poulsback_sampler_binding b = {
            .sampler = {.wrap_s = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                        .wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                        .min_img_filter = PIPE_TEX_FILTER_LINEAR,
                        .mag_img_filter = PIPE_TEX_FILTER_LINEAR,
                        .min_mip_filter = PIPE_TEX_MIPFILTER_NONE},
            .target = t.target,
            .format = format,
            .last_level = t.last_level,
            .resource = r};
        struct sgx535_texture_layout layout;
        uint32_t w = 0, h = 0;
        CHECK(r);
        /* one level of BGRA8 or BGRX8 is an image in rows on either core */
        const bool rows = poulsback_resource_texture(r, &layout) != 0;
        CHECK(rows == (!chain && (format == PIPE_FORMAT_B8G8R8A8_UNORM ||
                                  format == PIPE_FORMAT_B8G8R8X8_UNORM)));
        CHECK(rows ||
              (layout.type == SGX535_TEXTYPE_STRIDE) == (core == SGX_USE_SGX535 && !square));
        CHECK(poulsback_context_bias_texture(&b, &w, &h) == !square);
        CHECK(square || (w == 160 && h == 120));
        b.sampler.wrap_t = PIPE_TEX_WRAP_REPEAT;
        CHECK(!poulsback_context_bias_texture(&b, &w, &h));
        b.sampler.wrap_t = PIPE_TEX_WRAP_CLAMP_TO_EDGE;
        b.sampler.min_mip_filter = PIPE_TEX_MIPFILTER_NEAREST;
        CHECK(rows || !poulsback_context_bias_texture(&b, &w, &h));
        pipe_resource_reference(&r, NULL);
    }
}

/* Of two filters a LOD range of 0.6 to 0.75 leaves the one that minifies, and a fraction of level 1,
 * which rows have no words for. The SGX545 has no rows here and draws with the fraction, under every
 * wrap but the border, which is refused on either core. */
static void ranges(struct pipe_context *p)
{
    static const enum pipe_tex_wrap wraps[] = {PIPE_TEX_WRAP_REPEAT, PIPE_TEX_WRAP_MIRROR_REPEAT,
                                               PIPE_TEX_WRAP_CLAMP, PIPE_TEX_WRAP_CLAMP_TO_BORDER};
    for (unsigned i = 0; i < 2 * ARRAY_SIZE(wraps); i++) {
        const bool line = i & 1;
        const struct read r = {.target = line ? PIPE_TEXTURE_1D : PIPE_TEXTURE_2D,
                               .format = PIPE_FORMAT_L8_UNORM,
                               .width = 48,
                               .height = line ? 1 : 20,
                               .depth = 1,
                               .last_level = 5,
                               .wrap = wraps[i / 2],
                               .min = PIPE_TEX_FILTER_LINEAR,
                               .mag = PIPE_TEX_FILTER_NEAREST,
                               .mip = PIPE_TEX_MIPFILTER_LINEAR,
                               .least = 0.6f,
                               .most = 0.75f};
        const bool drawn_here = core == SGX_USE_SGX545 && r.wrap != PIPE_TEX_WRAP_CLAMP_TO_BORDER;
        draw(p, &(struct scene){.read = &r, .fs = line ? READING_FS("1D") : TEXTURED_FS});
        if (!takes == drawn_here)
            fprintf(stderr, "core %d, wrap %d, 1D %d: %u draws, skipped: %s\n", core, r.wrap, line,
                    takes, skipped);
        CHECK(drawn_here ? !skipped[0] && takes && captured.form.fractional_lod_clamp
                         : !takes && skipped[0]);
        plain(p);
    }
}

/* A draw like an earlier one takes what that one had, but for its texture's words: from its fragment
 * program, or as a KEPT draw. On an SGX545 two MIN_LODs differ in the fourth word alone. */
static void words_in_turn(struct pipe_context *p, bool kept_draws)
{
    struct poulsback_context *const c = (struct poulsback_context *)p;
    static const struct read levels = {.target = PIPE_TEXTURE_2D,
                                       .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                       .width = 64,
                                       .height = 64,
                                       .depth = 1,
                                       .last_level = 6,
                                       .wrap = PIPE_TEX_WRAP_CLAMP_TO_EDGE,
                                       .mip = PIPE_TEX_MIPFILTER_NEAREST};
    c->kept.pause = kept_draws ? 0 : TURNS; /* a call each without them */
    draw(p, &(struct scene){.fs = TEXTURED_FS, .read = &levels, .turns = true});
    CHECK(!skipped[0] && takes == TURNS &&
          memcmp(&taken[0].texture, &taken[1].texture, sizeof(taken[0].texture)));
    CHECK(core == SGX_USE_SGX535 || !memcmp(taken[0].texture.word, taken[1].texture.word, 12));
    for (unsigned i = 2; i < TURNS; i++)
        CHECK(!memcmp(&taken[i].texture, &taken[i & 1u].texture, sizeof(taken[0].texture)));
    CHECK(!c->kept.pause && (!kept_draws || !c->kept.missed));
}

/* An SGX545 has the colours of a DXT3 or DXT5 block whose first end is the larger number alone, so
 * the upload stores another one with its ends exchanged. */
static void block_uploads(struct pipe_context *p)
{
    static const enum pipe_format formats[] = {PIPE_FORMAT_DXT3_RGBA, PIPE_FORMAT_DXT5_RGBA};
    /* from byte 8 on: the ends 0x001f and 0xf800, four rows of the indices 0 to 3 */
    static const uint8_t given[16] = {9,    8,    7,    6,    5,    4,    3,    2,
                                      0x1f, 0x00, 0x00, 0xf8, 0xe4, 0xe4, 0xe4, 0xe4},
                         ordered[16] = {9,    8,    7,    6,    5,    4,    3,    2,
                                        0x00, 0xf8, 0x1f, 0x00, 0xb1, 0xb1, 0xb1, 0xb1};
    for (unsigned i = 0; i < ARRAY_SIZE(formats); i++) {
        const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                        .format = formats[i],
                                        .width0 = 4,
                                        .height0 = 4,
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .bind = PIPE_BIND_SAMPLER_VIEW};
        const struct pipe_box box = {.width = 4, .height = 4, .depth = 1};
        struct pipe_resource *r = p->screen->resource_create(p->screen, &t);
        struct pipe_transfer *transfer = NULL;
        CHECK(r);
        void *block = p->texture_map(p, r, 0, PIPE_MAP_WRITE, &box, &transfer);
        CHECK(block);
        memcpy(block, given, sizeof(given));
        p->texture_unmap(p, transfer);
        block = p->texture_map(p, r, 0, PIPE_MAP_READ, &box, &transfer);
        CHECK(block && !memcmp(block, core == SGX_USE_SGX545 ? ordered : given, sizeof(given)));
        p->texture_unmap(p, transfer);
        pipe_resource_reference(&r, NULL);
    }
}

/* Which levels of a mipmapped texture a frame draws into: no store leaves the level's own bytes,
 * and one in tiles is square with power-of-two sides, as a frame covers whole tiles. A small level
 * that is not square is drawn through a copy. */
static void level_targets(struct pipe_context *p)
{
    static const uint16_t sides[] = {1, 2, 3, 4, 8, 12, 16, 24, 32, 64};
    static const enum pipe_format formats[] = {PIPE_FORMAT_B8G8R8A8_UNORM,
                                               PIPE_FORMAT_B5G6R5_UNORM};
    const struct poulsback_context *const c = (const struct poulsback_context *)p;
    struct pipe_screen *const screen = p->screen;
    unsigned tiled = 0, refused = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(sides) * ARRAY_SIZE(sides) * ARRAY_SIZE(formats); i++) {
        const unsigned form = i % ARRAY_SIZE(formats), at = i / ARRAY_SIZE(formats);
        const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                        .format = formats[form],
                                        .width0 = sides[at % ARRAY_SIZE(sides)],
                                        .height0 = sides[at / ARRAY_SIZE(sides)],
                                        .depth0 = 1,
                                        .array_size = 1,
                                        .last_level = 1,
                                        .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
        if (t.width0 == 1 && t.height0 == 1)
            continue;
        struct pipe_resource *r = screen->resource_create(screen, &t);
        struct sgx535_texture_layout layout;
        CHECK(r && !poulsback_resource_texture(r, &layout));
        CHECK(core == SGX_USE_SGX535 || layout.type == SGX535_TEXTYPE_2D);
        for (unsigned level = 0; level < layout.levels; level++) {
            const uint32_t w = u_minify(t.width0, level), h = u_minify(t.height0, level);
            const struct pipe_framebuffer_state fb = {
                .width = (uint16_t)w,
                .height = (uint16_t)h,
                .nr_cbufs = 1,
                .cbufs[0] = {.texture = r, .format = t.format, .level = (uint8_t)level}};
            const bool target = !poulsback_context_level_target(c, r, level, 0),
                       whole = w == h && util_is_power_of_two_nonzero(w);
            CHECK(target || poulsback_context_copied_target(c, &fb));
            if (layout.type != SGX535_TEXTYPE_2D)
                continue;
            /* the store of one row of BGRA8 is that of rows */
            CHECK(!target || whole || (h == 1 && !form));
            CHECK(!target || core == SGX_USE_SGX535 || w >= 16 || h == 1);
            CHECK(!target || w * h * layout.element_bytes == layout.level_bytes[level]);
            tiled += target && whole, refused += !target && (w < 16 || h < 16);
        }
        pipe_resource_reference(&r, NULL);
    }
    CHECK(tiled && refused);
    /* so that a blit into a slice goes to the CPU before it ends the open frame */
    const struct pipe_resource volume = {.target = PIPE_TEXTURE_3D,
                                         .format = PIPE_FORMAT_B8G8R8A8_UNORM,
                                         .width0 = 16,
                                         .height0 = 16,
                                         .depth0 = 4,
                                         .array_size = 1,
                                         .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
    struct pipe_resource *r = screen->resource_create(screen, &volume);
    CHECK(r && !poulsback_context_level_target(c, r, 0, 1) == (core == SGX_USE_SGX535));
    pipe_resource_reference(&r, NULL);
}

/* A draw into LEVEL of a mipmapped WIDTH x HEIGHT texture, or of a cube's last face, over its old
 * picture: it is submitted into the level or, if that has no target words, into a copy in rows of the
 * level's size. Both ways of that copy keep every texel, of this level and of the others, as the core
 * stores them: the kernel here draws nothing. MIXED: with a depth buffer of 64 x 64. */
static void level_draw(struct pipe_context *p, enum pipe_format format,
                       enum pipe_texture_target target, unsigned width, unsigned height,
                       unsigned level, bool mixed)
{
    static const struct pipe_framebuffer_state none;
    const struct poulsback_context *const c = (const struct poulsback_context *)p;
    const unsigned faces = target == PIPE_TEXTURE_CUBE ? 6 : 1;
    const struct pipe_resource t = {.target = target,
                                    .format = format,
                                    .width0 = (uint16_t)width,
                                    .height0 = (uint16_t)height,
                                    .depth0 = 1,
                                    .array_size = (uint16_t)faces,
                                    .last_level = 2,
                                    .bind = PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET};
    struct pipe_resource *r = p->screen->resource_create(p->screen, &t), *depth = NULL;
    const unsigned bytes = util_format_get_blocksize(format);
    struct pipe_transfer *transfer;
    CHECK(r);
    for (unsigned pass = 0; pass < 2; pass++) {
        for (unsigned i = 0; i < 3u * faces; i++) {
            const unsigned l = i % 3u;
            struct pipe_box box;
            u_box_2d_zslice(0, 0, (int)(i / 3u), (int)u_minify(width, l), (int)u_minify(height, l),
                            &box);
            uint8_t *map =
                p->texture_map(p, r, l, pass ? PIPE_MAP_READ : PIPE_MAP_WRITE, &box, &transfer);
            CHECK(map);
            for (unsigned at = 0; at < (unsigned)(box.width * box.height) * bytes; at++) {
                const unsigned row = at / ((unsigned)box.width * bytes);
                uint8_t *b = map + row * transfer->stride + at % ((unsigned)box.width * bytes);
                const uint8_t want = (uint8_t)(at * 7u + row + 41u * i);
                if (pass)
                    CHECK(*b == want);
                else
                    *b = want;
            }
            p->texture_unmap(p, transfer);
        }
        if (pass)
            break;
        const unsigned w = u_minify(width, level), h = u_minify(height, level);
        if (mixed)
            depth = image(p->screen, PIPE_FORMAT_Z24X8_UNORM, PIPE_TEXTURE_2D, 0,
                          PIPE_BIND_DEPTH_STENCIL);
        const struct pipe_framebuffer_state fb = {
            .width = (uint16_t)(mixed ? MIN2(w, 64u) : w),
            .height = (uint16_t)(mixed ? MIN2(h, 64u) : h),
            .nr_cbufs = 1,
            .cbufs[0] = {.texture = r,
                         .format = format,
                         .level = (uint8_t)level,
                         .first_layer = (uint16_t)(faces - 1u),
                         .last_layer = (uint16_t)(faces - 1u)},
            .zsbuf = {.texture = depth, .format = depth ? depth->format : PIPE_FORMAT_NONE}};
        plain(p); /* its state and vertices stay */
        p->set_framebuffer_state(p, &fb);
        /* On the SGX535 the chain of a side that is no power of two lies in rows. The SGX545 stores
         * whole tiles of 16 x 16 in rows as long as the frame, so the level has to be both. The last
         * face of a small cube of 16 bits may start between two words, where no store of the SGX535
         * does. */
        const bool rows = core == SGX_USE_SGX535 && !(util_is_power_of_two_nonzero(width) &&
                                                      util_is_power_of_two_nonzero(height));
        const bool whole = rows || (w == h && util_is_power_of_two_nonzero(w) && bytes != 1 &&
                                    format != PIPE_FORMAT_R8G8_UNORM &&
                                    (w >= 16 ? core == SGX_USE_SGX535 || fb.width == w
                                             : core == SGX_USE_SGX535 && !mixed && faces == 1));
        CHECK(poulsback_context_copied_target(c, &fb) == !whole && !c->colour_copy.image == whole);
        takes = 0, skipped[0] = 0, captable_kernel.submits = 0;
        triangle(p, &(struct scene){.uncleared = true});
        p->flush(p, NULL, 0);
        /* on the SGX535 a draw of its own may load the old picture */
        CHECK(!skipped[0] && takes && captable_kernel.submits == 1 && !c->error);
        p->set_framebuffer_state(p, &none);
    }
    pipe_resource_reference(&depth, NULL);
    pipe_resource_reference(&r, NULL);
}

static void draws(void)
{
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen && poulsback_resource_core(screen) == core);
    struct pipe_context *p = screen->context_create(screen, NULL, 0);
    CHECK(p && ((const struct poulsback_context *)p)->core == core);
    plain(p);
    words_in_turn(p, false);
    words_in_turn(p, true);
    either(p, "old picture", &(struct scene){.uncleared = true});
    either(p, "a texture", &(struct scene){.fs = TEXTURED_FS});
    either(p, "a vertex's texture", &(struct scene){.vs = TEXTURED_VS});
    reads(p);
    repeats_in_the_box(p);
    centres(p);
    ranges(p);
    block_uploads(p);
    depth_reads(p);
    level_targets(p);
    depths(p);
    mapped(p, PIPE_FORMAT_Z24X8_UNORM);
    mapped(p, PIPE_FORMAT_Z24_UNORM_S8_UINT);
    part_blit(p, PIPE_MASK_S);
    if (core == SGX_USE_SGX545) /* the SGX535 draws the plain copies, too */
        part_blit(p, PIPE_MASK_Z);
    whole(p, &(struct scene){.texture = true});
    either(p, "an old level", &(struct scene){.texture = true, .uncleared = true});
    whole(p, &(struct scene){.alpha = true});
    either(p, "old alpha", &(struct scene){.alpha = true, .uncleared = true});
    static const struct {
        enum pipe_format format;
        enum pipe_texture_target target;
        uint8_t width, height;
    } level[] = {{PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_TEXTURE_2D, 64, 32},
                 {PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_TEXTURE_2D, 64, 64},
                 {PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_TEXTURE_2D, 128, 128},
                 {PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_TEXTURE_2D, 16, 16},
                 {PIPE_FORMAT_B5G6R5_UNORM, PIPE_TEXTURE_CUBE, 8, 8},
                 {PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_TEXTURE_CUBE, 32, 32},
                 {PIPE_FORMAT_B5G6R5_UNORM, PIPE_TEXTURE_2D, 8, 8},
                 {PIPE_FORMAT_B5G6R5_UNORM, PIPE_TEXTURE_2D, 24, 100},
                 {PIPE_FORMAT_A8_UNORM, PIPE_TEXTURE_2D, 64, 64},
                 {PIPE_FORMAT_R8_UNORM, PIPE_TEXTURE_2D, 32, 8},
                 {PIPE_FORMAT_R8G8_UNORM, PIPE_TEXTURE_2D, 32, 32}};
    for (unsigned i = 0; i < 4 * ARRAY_SIZE(level); i++)
        level_draw(p, level[i / 4].format, level[i / 4].target, level[i / 4].width,
                   level[i / 4].height, i & 1u, i & 2u);
    lacking(p, "a volume's slice", &(struct scene){.texture = true, .target = PIPE_TEXTURE_3D});
    whole(p, &(struct scene){.vs = PLANE_VS, .plane = true});
    whole(p, &(struct scene){.vs = PLANE_VS, .plane = true, .points = true});
    /* each varying has a size of the ten, and so has the plane */
    lacking(p, "program for the elements",
            &(struct scene){.vs = TEN_VS, .fs = TEN_FS, .plane = true});
    whole(p, &(struct scene){.scissor = true});
    CHECK(captable_kernel.mask_cut);
    whole(p, &(struct scene){.offset = true});
    CHECK(core == SGX_USE_SGX535 ||
          (captable_raster(0x41c) == 64 && captable_raster(0x420) == fui(1.0f)));
    whole(p, &(struct scene){.fs = FLAT_FS});
    whole(p, &(struct scene){.fs = SPRITE_FS, .points = true});
    /* a point has one vertex, so its colour is as well smooth, behind the coordinate */
    whole(p,
          &(struct scene){.vs = COLOUR_VS, .fs = SPRITE_COLOUR_FS, .flat = true, .points = true});
    whole(p, &(struct scene){.fs = ROUND_FS, .points = true, .blend = true});
    whole(p, &(struct scene){.fs = DISCARD_FS});
    /* the program without the flat colour, which the vertices still have */
    whole(p, &(struct scene){.vs = COLOUR_VS, .fs = FLAT_ALPHA_FS, .flat = true, .opaque = true});
    whole(p, &(struct scene){.vs = COLOUR_VS, .fs = FLAT_ALPHA_FS, .flat = true});
    whole(p, &(struct scene){.vs = SIDES_VS, .fs = SIDES_FS, .flat = true});
    whole(p, &(struct scene){.fs = DISCARD_FS, .points = true});
    blended(p);
    own_depths(p);
    CHECK(screen->caps.occlusion_query);
    whole(p, &(struct scene){.pair = true});
    whole(p, &(struct scene){.vs = COLOUR_VS, .fs = FLAT_ALPHA_FS, .flat = true, .pair = true});
    whole(p, &(struct scene){.fs = FLAT_FS, .pair = true});
    shaded(p);
    counted(p);
    plain(p);
    for (enum copy how = WHOLE; how < COPIES; how++) {
        copied(p, false, how);
        copied(p, true, how);
    }
    plain(p);
    p->destroy(p);
    if (core == SGX_USE_SGX545)
        counted_alone(screen);
    screen->destroy(screen);
    CHECK(!captable_held());
}

static GLuint linked(const char *const text[2])
{
    const GLuint program = GL(CreateProgram)();
    GLint status;
    for (unsigned k = 0; k < 2; k++) {
        const GLuint shader = GL(CreateShader)(k ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        GL(ShaderSource)(shader, 1, &text[k], NULL);
        GL(CompileShader)(shader);
        GL(AttachShader)(program, shader);
        GL(DeleteShader)(shader);
    }
    GL(BindAttribLocation)(program, 0, "at");
    GL(LinkProgram)(program);
    GL(GetProgramiv)(program, GL_LINK_STATUS, &status);
    CHECK(status);
    return program;
}
struct varying {
    const char *declared, *written, *value, *read; /* VALUE of a vec4 in the vertex shader */
    bool colour;                                   /* flat by the shade model alone */
};
/* The first iteration of a triangle that hands V on, computed from SOURCE. */
static uint32_t iterated(const struct varying *v, const char *precision, const char *source)
{
    static const float at[3][4] = {{-1, -1, 0, 1}, {1, -1, 0, 1}, {0, 1, 0, 1}};
    char vs[384], fs[256];
    snprintf(vs, sizeof(vs),
             "attribute vec4 at; uniform vec4 same; uniform int rounds; %s\n"
             "void main() { vec4 sum = same; for (int i = 0; i < rounds; i++) sum += 0.2;\n"
             "vec4 from = %s; gl_Position = at; %s = %s; }\n",
             v->declared, source, v->written, v->value);
    snprintf(fs, sizeof(fs), "%s %s\nvoid main() { gl_FragColor = vec4(%s); }\n", precision,
             v->declared, v->read);
    const GLuint program = linked((const char *const[]){vs, fs});
    GL(UseProgram)(program);
    GL(Uniform4f)(GL(GetUniformLocation)(program, "same"), 0.1f, 0.2f, 0.3f, 0.4f);
    GL(Uniform1i)(GL(GetUniformLocation)(program, "rounds"), 3);
    GL(EnableVertexAttribArray)(0);
    GL(VertexAttribPointer)(0, 4, GL_FLOAT, GL_FALSE, 0, at);
    takes = 0, skipped[0] = 0;
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
    GL(Finish)();
    if (skipped[0])
        fprintf(stderr, "core %d, %s of %s, skipped: %s\n", core, v->written, source, skipped);
    CHECK(!skipped[0] && takes == 1 && taken[0].iterations == 1);
    GL(UseProgram)(0);
    GL(DeleteProgram)(program);
    CHECK(GL(GetError)() == GL_NO_ERROR);
    return taken[0].iteration;
}
/* A varying that is alike on every vertex reaches the driver flat: Mesa's linker makes it so. The
 * SGX545 iterates it as it does one that differs, the SGX535 by its flat form. */
static void alike(gl_api api)
{
    static const struct varying rows[] = {
        {"varying float v;", "v", "from.x", "v", false},
        {"varying vec2 v;", "v", "from.xy", "v, v", false},
        {"varying vec3 v;", "v", "from.xyz", "v, 1", false},
        {"varying vec4 v;", "v", "from", "v", false},
        {"", "gl_TexCoord[0]", "from", "gl_TexCoord[0]", false},
        {"", "gl_FogFragCoord", "from.x", "gl_FogFragCoord", false},
        {"", "gl_FrontColor", "from", "gl_Color", true},
        {"", "gl_FrontSecondaryColor", "from", "gl_SecondaryColor", true}};
    const bool es = api == API_OPENGLES2;
    const char *const precision = es ? "precision mediump float;" : "";
    struct pipe_frontend_screen frontend = {
        .screen = poulsback_drm_screen_create(captable_device(), NULL)};
    CHECK(frontend.screen);
    struct st_context *st = gl_context_current(&frontend, api, NULL);
    gl_target(64);
    for (unsigned r = 0; r < (es ? 4u : ARRAY_SIZE(rows)); r++)
        for (unsigned flat = 0; flat < (es ? 1u : 2u); flat++) {
            if (!es)
                GL(ShadeModel)(flat ? GL_FLAT : GL_SMOOTH);
            const uint32_t differs = iterated(&rows[r], precision, "at");
            const uint32_t uniform = iterated(&rows[r], precision, "same * 2.0");
            const uint32_t loop = iterated(&rows[r], precision, "sum");
            CHECK(uniform == loop);
            CHECK((uniform == differs) == (core == SGX_USE_SGX545 || rows[r].colour));
        }
    st_destroy_context(st);
    st_screen_destroy(&frontend);
    frontend.screen->destroy(frontend.screen);
    CHECK(!captable_held());
}

int main(void)
{
    static const struct {
        uint32_t id, caps;
    } cores[SGX_USE_CORES] = {
        [SGX_USE_SGX535] = {POULSBACK_GPU_CORE_SGX535,
                            POULSBACK_GPU_CAP_ENGINE | POULSBACK_GPU_CAP_2D},
        [SGX_USE_SGX545] = {POULSBACK_GPU_CORE_SGX545, POULSBACK_GPU_CAP_ENGINE}};
    for (core = SGX_USE_SGX535; core < SGX_USE_CORES; core++) {
        captable_core(cores[core].id, cores[core].caps);
        alike(API_OPENGLES2);
        alike(API_OPENGL_COMPAT);
        draws();
        /* without an engine for it */
        captable_core(cores[core].id, 0);
        CHECK(!poulsback_drm_screen_create(captable_device(), NULL));
    }
    captable_core(~(uint32_t)POULSBACK_GPU_CORE_SGX535, POULSBACK_GPU_CAP_ENGINE);
    CHECK(!poulsback_drm_screen_create(captable_device(), NULL));
    printf("poulsback-gpu-core: %u checks passed\n", checks);
    return 0;
}

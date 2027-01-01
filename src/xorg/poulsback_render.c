// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* EXA Composite on the 3D core, through the compiler, writer and engine Mesa uses
 * (docs/internals/mesa/x-rendering.md#exa-render); a plain Over and a turned copy go to the 2D core
 * instead, in X's open 2D job. Prepare keeps the Pictures and Done draws the collected rectangles; X
 * does not wait for the jobs. Only a batch that is known not to be submitted may be drawn again by
 * fb. After an unknown result the engine and its BOs stay held and
 * the GPU is lost. */
#include "poulsback_render.h"
#include "poulsback_copy.h"
#include "poulsback_render_route.h"
#include "poulsback_render_trap.h"
#include "poulsback_render_tile.h"
#include "poulsback_engine.h"
#include "poulsback_fence.h"
#include "poulsback_refuse.h"
#include "poulsback_video_draw.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_exec_uapi.h"
#include "sgx535_render.h"
#include "sgx535_vertex.h"
#include "sgx535_isp_words.h"
#include "sgx535_pixel_pds.h"
#include "sgx_frame_core.h"
#include "dix.h"
#include "picturestr.h"
#include "fb.h"
#include "fbpict.h"
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <xf86drm.h>

struct render_program {
    int op; /* XRender operator */
    uint8_t rounding;
    struct sgx535_render_key key;
    struct sgx535_fs_variant variant;
    struct render_program *next;
};

/* Render's source and mask are samplers 0 and 1; planar YUV reads a third plane. */
#define RENDER_SAMPLERS 3
_Static_assert(RENDER_SAMPLERS == POULSBACK_VIDEO_PLANES,
               "a video frame's planes are the samplers");
_Static_assert(POULSBACK_RENDER_STAGE_MAX == POULSBACK_VIDEO_TARGET_MAX,
               "the stage is the 3D core's largest target");
struct poulsback_render {
    struct poulsback_engine *engine;
    struct render_program *programs, *program;
    /* The program prepare_composite chose, None's per-pixel coverage test included; inside() may
     * replace it for a run. */
    struct render_program *coverage;
    struct sgx535_vertex_code vertex_code;
    struct poulsback_frame_gpu_program vertex;
    struct poulsback_frame_fragment fragment;
    uint32_t constants[SGX535_FS_MAX_CONSTANTS], generation;
    uint32_t solid; /* a solid source's a8r8g8b8 */
    enum sgx_use_core core;
    PicturePtr picture[3];
    PixmapPtr sampled[RENDER_SAMPLERS], target;
    struct sgx535_texture_layout layout[RENDER_SAMPLERS];
    struct sgx_texture_words texture[RENDER_SAMPLERS];
    /* The collected rectangles, or a staged tile's parts of them while it draws. */
    struct poulsback_render_rect *rect, rects[POULSBACK_FRAME_WINDOW_DRAWS],
        parts[POULSBACK_FRAME_WINDOW_DRAWS];
    /* A target over the 3D core's size is drawn a tile at a time into the stage, which the 2D core
     * fills from the target and copies back (poulsback_render_tile.h). stage_on: jobs target the
     * stage, at the tile's origin. */
    Bool staged, stage_on;
    int stage_x, stage_y;
    PixmapPtr stage;
    struct poulsback_pixmap *stage_priv;
    unsigned long staged_tiles, staged_quads;
    uint32_t count;
    Bool active, held, unknown; /* UNKNOWN: held for a job that may be on the GPU */
    unsigned long prepared, submitted, completed, quads, masked, refused;
    unsigned long outside; /* draws whose source the texture unit may not read whole */
    /* Jobs of draw_quads, outside the counters above, and those of them that are a copy alone. */
    unsigned long quad_jobs, copy_jobs;
    /* The next job is rect[0] alone, the source's words onto the target's pixels, which may be
     * among those it reads where the core orders its tiles (copy_alone). */
    Bool alone;
    /* The 2D core's operation for the composite being collected, SUBMIT_2D's kind (0: the 3D core
     * draws) and flags. */
    uint32_t twod, twod_flags;
    unsigned long twod_quads[2]; /* turned copies and Overs drawn by the 2D core */
    /* The route of the composite being collected. */
    enum poulsback_route_class route;
    Bool must_gpu;
    unsigned long declined; /* Requests the table's measured-fb rule left to fb. */
    unsigned long gated;    /* Quads its size gate, or a turned read past the source, left to fb. */
    /* 3D-core jobs onto a promoted root buffer: those that only its own rule left to fb; */
    unsigned long promoted_fb;
    /* those the GPU drew: [0] an operand needed it, [1] over the cap; the largest of [1] in
     * pixels. */
    unsigned long promoted_gpu[2];
    uint64_t promoted_gpu_px_max;
    unsigned long op_quads[2]; /* Src and Over */
    TrapezoidsProcPtr trapezoids;
    TrianglesProcPtr triangles;
    CompositeProcPtr composite;
    TrapezoidsProcPtr fb_trapezoids;
    TrianglesProcPtr fb_triangles;
    unsigned long shapes; /* Shape and filtered requests answered by fb on the CPU. */
    struct poulsback_route_fb_over fb_over;
    unsigned long single_over; /* Declined Overs whose OutReverse/Add split was refused. */
    unsigned long split_traps; /* Trapezoid requests drawn in parts (split_trapezoids)... */
    unsigned long split_boxes; /* ...and those of them with a box drawn without a mask; */
    unsigned long fill_boxes;  /* boxes and clears of the rest drawn as fills (fill_region). */
    unsigned long fill_clears;
    unsigned long inside_quads; /* Quads drawn without None's coverage test. */
    unsigned long inside_kept;  /* Runs inside their operands whose Pad twin did not compile. */
    unsigned long runs;         /* Flushes' runs after their first: a change of inside reads. */
};

/* XRender's operators on premultiplied colours. The fragment program has already multiplied the
 * source by the mask. */
static Bool blend(int op, Bool opaque, struct sgx535_fs_epilogue_key *out)
{
    struct sgx535_fs_epilogue_key key = {.target = opaque ? SGX535_FS_TARGET_RGB8
                                                          : SGX535_FS_TARGET_B8G8R8A8,
                                         .colormask = 15,
                                         .blend = 1,
                                         .rounding = SGX535_FS_ROUND_TERMS};
    uint8_t source = SGX535_FS_ZERO, destination = SGX535_FS_ZERO;
    switch (op) {
    case PictOpClear:
        break;
    case PictOpSrc:
        key.blend = 0;
        source = SGX535_FS_ONE;
        break;
    case PictOpDst:
        destination = SGX535_FS_ONE;
        break;
    case PictOpOver:
        source = SGX535_FS_ONE;
        destination = SGX535_FS_ONE_MINUS_SRC_ALPHA;
        break;
    case PictOpOverReverse:
        source = SGX535_FS_ONE_MINUS_DST_ALPHA;
        destination = SGX535_FS_ONE;
        break;
    case PictOpIn:
        source = SGX535_FS_DST_ALPHA;
        break;
    case PictOpInReverse:
        destination = SGX535_FS_SRC_ALPHA;
        break;
    case PictOpOut:
        source = SGX535_FS_ONE_MINUS_DST_ALPHA;
        break;
    case PictOpOutReverse:
        destination = SGX535_FS_ONE_MINUS_SRC_ALPHA;
        break;
    case PictOpAtop:
        source = SGX535_FS_DST_ALPHA;
        destination = SGX535_FS_ONE_MINUS_SRC_ALPHA;
        break;
    case PictOpAtopReverse:
        source = SGX535_FS_ONE_MINUS_DST_ALPHA;
        destination = SGX535_FS_SRC_ALPHA;
        break;
    case PictOpXor:
        source = SGX535_FS_ONE_MINUS_DST_ALPHA;
        destination = SGX535_FS_ONE_MINUS_SRC_ALPHA;
        break;
    case PictOpAdd:
        source = destination = SGX535_FS_ONE;
        break;
    default:
        return FALSE;
    }
    key.rgb_src = key.alpha_src = source;
    key.rgb_dst = key.alpha_dst = destination;
    *out = key;
    return TRUE;
}

/* Whether a Picture's FILTER gives each pixel its own texel when there is no transform: the samples
 * are texel centres, where bilinear weights the other three texels by 0. A convolution reads its
 * whole kernel there too. The server resolves Good and Best to Bilinear before a Picture holds
 * them. */
static Bool filter_exact(int filter)
{
    return filter == PictFilterNearest || filter == PictFilterBilinear || filter == PictFilterFast;
}

static Bool picture_supported(PicturePtr p, Bool source, Bool mask)
{
    if (!p || p->alphaMap || p->transform || !filter_exact(p->filter) || p->componentAlpha ||
        (p->repeat && p->repeatType != RepeatNormal && p->repeatType != RepeatPad))
        return FALSE;
    if (!p->pDrawable)
        return source && p->pSourcePict && p->pSourcePict->type == SourcePictTypeSolidFill;
    if ((source || mask) && p->pDrawable->type != DRAWABLE_PIXMAP)
        return FALSE; /* A window is a view into a potentially larger backing pixmap. */
    const Bool rgb32 = p->format == PICT_a8r8g8b8 || p->format == PICT_x8r8g8b8;
    const Bool xbgr = p->format == PICT_x8b8g8r8;
    return mask ? p->format == PICT_a8 || rgb32 || xbgr
                : rgb32 || (source && p->format == PICT_a8) || (source && xbgr);
}

static uint8_t mask_kind(PicturePtr mask)
{
    if (!mask)
        return SGX535_RENDER_MASK_NONE;
    if (mask->format == PICT_a8)
        return SGX535_RENDER_MASK_A8;
    return mask->format == PICT_a8r8g8b8 ? SGX535_RENDER_MASK_ARGB : SGX535_RENDER_MASK_XRGB;
}

static uint8_t repeat_mode(PicturePtr p)
{
    if (!p || !p->repeat)
        return SGX535_RENDER_NONE;
    return p->repeatType == RepeatPad ? SGX535_RENDER_PAD : SGX535_RENDER_NORMAL;
}

/* The background object loads the target by its stride, hence the limits on the pitch, and through
 * the texture unit, hence the least address (texture()). */
Bool poulsback_render_target_fits(enum sgx_use_core core, PixmapPtr pixmap,
                                  const struct poulsback_pixmap *d)
{
    return d && d->map && d->gpu_va && d->gpu_va <= UINT32_MAX &&
           d->gpu_va >= sgx_frame_core_of(core)->texture_from &&
           pixmap->drawable.bitsPerPixel == 32 &&
           (uint32_t)pixmap->devKind ==
               poulsback_frame_load_pitch(pixmap->drawable.width, pixmap->drawable.height);
}

/* A target over the 3D core's size that the 2D core can copy. */
static Bool target_stages(PixmapPtr pixmap, const struct poulsback_pixmap *d)
{
    return d && d->map &&
           (pixmap->drawable.width > POULSBACK_VIDEO_TARGET_MAX ||
            pixmap->drawable.height > POULSBACK_VIDEO_TARGET_MAX) &&
           poulsback_exa_copies(pixmap);
}

static PixmapPtr job_target(const struct poulsback_render *r)
{
    return r->stage_on ? r->stage : r->target;
}

static Bool composite_ok(int op, PicturePtr src, PicturePtr mask, PicturePtr dst)
{
    if (op == PictOpDst)
        return TRUE; /* The identity ignores every sampled picture. */
    struct sgx535_fs_epilogue_key key;
    return picture_supported(dst, FALSE, FALSE) && blend(op, dst->format == PICT_x8r8g8b8, &key) &&
           picture_supported(src, TRUE, FALSE) && (!mask || picture_supported(mask, FALSE, TRUE));
}

/* Whether the composite is a copy, turned by 180 degrees, of the same format from a drawable that is
 * the whole of its pixmap. */
static Bool turned_copy(int op, PicturePtr src, PicturePtr mask, PicturePtr dst)
{
    const DrawablePtr s = src ? src->pDrawable : NULL;
    if (op != PictOpSrc || mask || !s || !src->transform || src->alphaMap ||
        src->filter != PictFilterNearest || src->format != dst->format ||
        !picture_supported(dst, FALSE, FALSE) || s->x || s->y)
        return 0;
    if (s->type == DRAWABLE_WINDOW) {
        const PixmapPtr pixmap = s->pScreen->GetWindowPixmap((WindowPtr)s);
        if (pixmap->drawable.width != s->width || pixmap->drawable.height != s->height)
            return 0;
#ifdef COMPOSITE
        if (pixmap->screen_x || pixmap->screen_y)
            return 0;
#endif
    }
    return poulsback_copy_turn((const int32_t (*)[3])src->transform->matrix);
}

static Bool CheckComposite(int op, PicturePtr src, PicturePtr mask, PicturePtr dst)
{
    struct poulsback_render *r = pb_of(xf86ScreenToScrn(dst->pDrawable->pScreen))->render;
    if (r && poulsback_route_fb_over_refuses(&r->fb_over, op == PictOpOver,
                                             op == PictOpOutReverse || op == PictOpAdd, src, mask,
                                             dst)) {
        r->single_over++;
        return FALSE;
    }
    return composite_ok(op, src, mask, dst) || turned_copy(op, src, mask, dst);
}

/* PIXMAP's texture words as FORMAT, those of R's core. U8U8 reads an 8-bit pixmap as byte pairs
 * (NV12's interleaved chroma): half as many texels, at the pixmap's own pitch. A client's buffer of
 * the general class may lie where the core's texture unit loses bits of an address: fb draws from
 * it. X's own pixmaps never do. */
static Bool texture(struct poulsback_render *r, PixmapPtr pixmap, enum sgx535_texel_format format,
                    struct sgx535_texture_layout *layout, struct sgx_texture_words *words)
{
    const struct sgx_frame_core *core = sgx_frame_core_of(r->core);
    struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(pixmap);
    const struct sgx535_texture_sampler sampler = {
        .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE}};
    const struct sgx535_texture_view view = {0};
    const Bool pair = format == SGX535_TEXEL_U8U8;
    if (!priv || !priv->map || !priv->gpu_va || priv->gpu_va > UINT32_MAX || !priv->handle ||
        pixmap->devKind <= 0 || (pair && pixmap->drawable.bitsPerPixel != 8) ||
        (pair ? core->texture_rows(layout, format, pixmap->drawable.width / 2u,
                                   pixmap->drawable.height, (uint32_t)pixmap->devKind)
              : core->texture_layout(layout, SGX535_TEXTURE_2D, format, pixmap->drawable.width,
                                     pixmap->drawable.height, 1, 0, true)) != SGX535_TEXTURE_OK ||
        layout->level_pitch[0] != (uint32_t)pixmap->devKind || layout->size > priv->size)
        return FALSE;
    if (priv->gpu_va < core->texture_from) {
        if (!r->outside++)
            xf86Msg(X_INFO,
                    "%s: Render: the texture unit may not reach a client's buffer at 0x%08x: fb "
                    "draws from it\n",
                    POULSBACK_NAME, (unsigned)priv->gpu_va);
        return FALSE;
    }
    poulsback_exa_settle(pixmap);
    return core->texture_words(layout, &sampler, &view, (uint32_t)priv->gpu_va, words) ==
           SGX535_TEXTURE_OK;
}

static struct render_program *program(struct poulsback_render *r, int op,
                                      const struct sgx535_render_key *key)
{
    struct sgx535_fs_epilogue_key epilogue;
    if (!blend(op, key->target_opaque, &epilogue))
        return NULL;
    struct render_program *p;
    for (p = r->programs; p; p = p->next)
        if (p->op == op && p->rounding == epilogue.rounding && !memcmp(&p->key, key, sizeof(*key)))
            return p;
    p = calloc(1, sizeof(*p));
    if (!p)
        return NULL;
    if (!poulsback_video_program(r->core, key, &epilogue, &p->variant)) {
        free(p);
        return NULL;
    }
    p->op = op;
    p->rounding = epilogue.rounding;
    p->key = *key;
    p->next = r->programs;
    r->programs = p;
    POULSBACK_TRACE("Render: compiled variant %llu op %u source %u mask %u repeat %u/%u: "
                    "%u instructions\n",
                    (unsigned long long)(uintptr_t)p, (unsigned)op, key->source, key->mask,
                    key->source_repeat, key->mask_repeat, p->variant.instruction_count);
    return p;
}

static bool render_constant(void *user, const struct sgx535_fs_constant *c, uint32_t *out)
{
    const struct poulsback_render *r = user;
    switch (c->kind) {
    case SGX535_FS_CONSTANT_UNIFORM: {
        static const uint8_t shift[4] = {16, 8, 0, 24};
        float value = (float)(r->solid >> shift[c->value] & 0xffu) / 255.0f;
        memcpy(out, &value, sizeof(value));
        return true;
    }
    case SGX535_FS_CONSTANT_TEXSIZE: {
        /* The sampler's width in texels, for the packed video sources' luma parity. */
        if (c->value & 3u)
            return false;
        if (c->value >> 2 >= RENDER_SAMPLERS)
            return false;
        const float width = (float)r->layout[c->value >> 2].width;
        memcpy(out, &width, sizeof(width));
        return true;
    }
    default:
        return false;
    }
}

static Bool fragment(struct poulsback_render *r)
{
    uint32_t bos[RENDER_SAMPLERS], count = 0;
    for (unsigned t = 0; t < RENDER_SAMPLERS; t++)
        if (r->sampled[t]) {
            struct poulsback_pixmap *priv = exaGetPixmapDriverPrivate(r->sampled[t]);
            bos[count++] = priv->handle;
        }
    const struct poulsback_video_sources src = {.words = r->texture,
                                                .samplers = RENDER_SAMPLERS,
                                                .bos = bos,
                                                .bo_count = count,
                                                .constant = render_constant,
                                                .user = r};
    return poulsback_video_fragment(&r->program->variant, (uintptr_t)r->program, ++r->generation,
                                    &src, r->constants, &r->fragment);
}

/* Whether a CPU access to the operand would wait for the GPU. pending stays set until a CPU access
 * waits, so it is polled here: otherwise every composite after one GPU job would count as forced
 * onto the GPU. */
static Bool operand_busy(struct poulsback_pixmap *priv)
{
    if (priv->shared || poulsback_exa_queued(priv))
        return TRUE;
    struct pollfd idle = {.fd = priv->fd, .events = POLLOUT};
    if (priv->pending && poll(&idle, 1, 0) == 1)
        poulsback_exa_idle(priv);
    return priv->pending;
}

/* Collects rectangles for the 2D core. */
static void begin_twod(struct poulsback_render *r, PicturePtr src, PicturePtr dst,
                       PixmapPtr src_pixmap, PixmapPtr dst_pixmap, Bool must_gpu, Bool turned)
{
    poulsback_exa_settle(src_pixmap); /* blend_pct reads it */
    r->picture[0] = src, r->picture[1] = NULL, r->picture[2] = dst;
    r->sampled[0] = src_pixmap, r->sampled[1] = NULL;
    r->target = dst_pixmap;
    r->twod = turned ? POULSBACK_2D_COPY : POULSBACK_2D_OVER;
    r->twod_flags = turned ? POULSBACK_2D_TURN_180 : 0;
    r->route = POULSBACK_ROUTE_OVER_2D;
    r->must_gpu = must_gpu;
    r->active = TRUE;
}

static Bool prepare_composite(int op, PicturePtr src, PicturePtr mask, PicturePtr dst,
                              PixmapPtr src_pixmap, PixmapPtr mask_pixmap, PixmapPtr dst_pixmap)
{
    struct poulsback *pb = pb_of(xf86ScreenToScrn(dst_pixmap->drawable.pScreen));
    struct poulsback_render *r = pb->render;
    if (!r || !pb->accel || r->held)
        return FALSE;
    if (turned_copy(op, src, mask, dst)) {
        if (!pb->twod_turn)
            return FALSE;
        struct poulsback_pixmap *s = exaGetPixmapDriverPrivate(src_pixmap);
        poulsback_exa_pass_client_pixels(src_pixmap, dst_pixmap, poulsback_exa_now_ms());
        /* fb reads an idle WB source at cache speed. */
        if (!poulsback_exa_transfers(pb, src_pixmap, dst_pixmap) ||
            (!(s->flags & POULSBACK_BO_CPU_WC) && !operand_busy(s)))
            return FALSE;
        begin_twod(r, src, dst, src_pixmap, dst_pixmap, TRUE, TRUE);
        return TRUE;
    }
    if (!composite_ok(op, src, mask, dst))
        return FALSE;
    if (op == PictOpDst) {
        /* Nothing to draw: Composite ignores the rectangles. */
        r->active = FALSE;
        return TRUE;
    }
    struct poulsback_pixmap *d = exaGetPixmapDriverPrivate(dst_pixmap);
    struct sgx535_render_key key = {.op = SGX535_RENDER_SRC,
                                    .source = !src->pDrawable                ? SGX535_RENDER_SOLID
                                              : src->format == PICT_x8r8g8b8 ? SGX535_RENDER_XRGB
                                              : src->format == PICT_a8       ? SGX535_RENDER_A8
                                              : src->format == PICT_x8b8g8r8 ? SGX535_RENDER_XBGR
                                                                             : SGX535_RENDER_ARGB,
                                    .mask = mask_kind(mask),
                                    .source_repeat = repeat_mode(src),
                                    .mask_repeat = repeat_mode(mask),
                                    .target_opaque = dst->format == PICT_x8r8g8b8};
    const uint32_t now = poulsback_exa_now_ms();
    poulsback_exa_pass_client_pixels(src_pixmap, dst_pixmap, now);
    poulsback_exa_pass_client_pixels(mask_pixmap, dst_pixmap, now);
    /* Repeat None is transparent outside the source, where an Over draws nothing: the 2D core clips
     * to the source, and to a target of any size. A target with alpha stays with the 3D core and
     * fb: the 2D core's route was measured onto the front, which has none. */
    if (pb->twod_over && op == PictOpOver && !mask && key.source == SGX535_RENDER_ARGB &&
        key.target_opaque && key.source_repeat == SGX535_RENDER_NONE && src_pixmap &&
        poulsback_exa_transfers(pb, src_pixmap, dst_pixmap)) {
        struct poulsback_pixmap *s = exaGetPixmapDriverPrivate(src_pixmap);
        const Bool must_gpu = (operand_busy(d) && !d->promoted) ||
                              (s->flags & POULSBACK_BO_CPU_WC) || operand_busy(s);
        if (!must_gpu && !(d->flags & POULSBACK_BO_CPU_WC))
            return FALSE;
        begin_twod(r, src, dst, src_pixmap, dst_pixmap, must_gpu, FALSE);
        return TRUE;
    }
    const Bool fits = poulsback_render_target_fits(r->core, dst_pixmap, d);
    const Bool staged = !fits && target_stages(dst_pixmap, d);
    if ((!staged && !fits) || (src->pDrawable && !src_pixmap) || (mask && !mask_pixmap))
        return FALSE;
    /* A promoted root buffer that is busy still goes by size: what keeps it busy is mostly X's own
     * 2D copies, and fb waits for them in PrepareAccess. */
    Bool must_gpu = operand_busy(d) && !d->promoted;
    Bool in_job = poulsback_exa_queued(d); /* an operand X's open 2D job names */
    const PixmapPtr sampled[RENDER_SAMPLERS] = {src_pixmap, mask_pixmap};
    for (unsigned t = 0; t < 2; t++) {
        if (!sampled[t])
            continue;
        struct poulsback_pixmap *p = exaGetPixmapDriverPrivate(sampled[t]);
        if (!p || p->handle == d->handle)
            return FALSE;
        must_gpu |= (p->flags & POULSBACK_BO_CPU_WC) || operand_busy(p);
        in_job |= poulsback_exa_queued(p);
    }
    if (!must_gpu && !(d->flags & POULSBACK_BO_CPU_WC))
        return FALSE;
    /* pixman's own test: an alpha below 0xffff blends. */
    const Bool opaque_solid =
        !src->pDrawable && src->pSourcePict->solidFill.fullcolor.alpha == 0xffffu;
    const enum poulsback_route_class route =
        poulsback_route_class_of(op == PictOpSrc    ? POULSBACK_ROUTE_SRC
                                 : op == PictOpOver ? POULSBACK_ROUTE_OVER
                                 : op == PictOpAtop ? POULSBACK_ROUTE_ATOP
                                 : op == PictOpAdd  ? POULSBACK_ROUTE_ADD
                                                    : POULSBACK_ROUTE_OTHER,
                                 opaque_solid, &key);
    if (!must_gpu && route == POULSBACK_ROUTE_FB) {
        r->declined++; /* measured: fb is faster at every size */
        return FALSE;
    }
    /* The batch is a job of its own: X's open 2D job goes first only when it names an operand, and
     * before the samplers are set, which it uses itself without a 2D core. */
    if (in_job)
        poulsback_exa_flush(pb);
    for (unsigned t = 0; t < 2; t++)
        if (sampled[t] && !texture(r, sampled[t],
                                   (t == 1 || key.source == SGX535_RENDER_A8) &&
                                           sampled[t]->drawable.bitsPerPixel == 8
                                       ? SGX535_TEXEL_U8
                                       : SGX535_TEXEL_B8G8R8A8_UNORM,
                                   &r->layout[t], &r->texture[t]))
            return FALSE;
    if (!pb->accel || !(r->coverage = r->program = program(r, op, &key)))
        return FALSE;
    if (!r->engine && poulsback_engine_create(pb->fd, &r->engine))
        return FALSE;
    memcpy(r->sampled, sampled, sizeof(sampled));
    r->target = dst_pixmap;
    r->staged = staged;
    r->picture[0] = src, r->picture[1] = mask, r->picture[2] = dst;
    if (key.source == SGX535_RENDER_SOLID)
        r->solid = src->pSourcePict->solidFill.color;
    if (!fragment(r))
        return FALSE;
    poulsback_exa_settle(dst_pixmap);
    r->route = route;
    r->must_gpu = must_gpu;
    r->active = TRUE;
    r->prepared++;
    return TRUE;
}

/* Notes a declined Over with a mask so that EXA does not split it (CheckComposite), and only where
 * EXA would, with a component-alpha mask or a solid source: a note EXA does not use up would refuse
 * an unrelated composite. */
static Bool PrepareComposite(int op, PicturePtr src, PicturePtr mask, PicturePtr dst,
                             PixmapPtr src_pixmap, PixmapPtr mask_pixmap, PixmapPtr dst_pixmap)
{
    if (prepare_composite(op, src, mask, dst, src_pixmap, mask_pixmap, dst_pixmap))
        return TRUE;
    struct poulsback_render *r = pb_of(xf86ScreenToScrn(dst_pixmap->drawable.pScreen))->render;
    /* As EXA's isSrcSolid. */
    const Bool solid = src->pDrawable
                           ? src->repeat && (src->pDrawable->width | src->pDrawable->height) == 1
                           : src->pSourcePict->type == SourcePictTypeSolidFill;
    if (r && op == PictOpOver && mask && (mask->componentAlpha || solid))
        poulsback_route_fb_over_note(&r->fb_over, src, mask, dst);
    return FALSE;
}

/* The shape's state is the window's only; each draw brings its own programs. */
static void shape(uint32_t width, uint32_t height, struct poulsback_frame_shape *s)
{
    poulsback_video_shape(width, height, s);
}

static void vertices(const struct poulsback_render *r, const struct poulsback_render_rect *rect,
                     const struct poulsback_render_band *band, float output[6][8])
{
    float size[2][2] = {{0, 0}, {0, 0}};
    for (unsigned t = 0; t < 2; t++)
        if (r->sampled[t])
            size[t][0] = (float)r->layout[t].width, size[t][1] = (float)r->layout[t].height;
    poulsback_render_vertices(rect, band, r->stage_on ? r->stage_x : 0,
                              r->stage_on ? r->stage_y : 0, size, output);
}

/* The rows a job renders, from COUNT rectangles, at full width. A staged tile's are the stage's,
 * from the tile's origin. */
static struct poulsback_render_band band_of(const struct poulsback_render *r, uint32_t first,
                                            uint32_t count)
{
    const DrawablePtr target = &job_target(r)->drawable;
    return poulsback_render_band_of(&r->rect[first], count, target->width, target->height,
                                    r->stage_on ? r->stage_y : 0);
}

struct band_quads {
    const struct poulsback_render *r;
    uint32_t first;
    struct poulsback_render_band band;
};

static void band_vertices(void *user, uint32_t i, float out[6][POULSBACK_VIDEO_DRAW_FLOATS])
{
    const struct band_quads *q = user;
    vertices(q->r, &q->r->rect[q->first + i], &q->band, out);
}

/* The quads of a job from FIRST on, at most *COUNT and in *COUNT those that fit, as the open frame's
 * draws in *BAND of the target. */
static int batch_draws(struct poulsback *pb, uint32_t first, uint32_t *count,
                       struct poulsback_render_band *band)
{
    struct poulsback_render *r = pb->render;
    struct poulsback_frame_shape s;
    struct poulsback_frame_gpu_draw draw;
    struct band_quads quads = {r, first};
    int error;
    poulsback_video_draw_init(&r->vertex, &r->fragment, &draw);
    for (;;) {
        quads.band = band_of(r, first, *count);
        /* Without a 2D core X's copies are such jobs, most of them a window's. A composite's stay
         * at full width, which the route table's prices were measured with, and so does Xv beside a
         * 2D core. */
        if (!r->active && !pb->twod)
            poulsback_render_band_columns(&r->rect[first], *count, &quads.band);
        shape(quads.band.width, quads.band.height, &s);
        error = poulsback_video_prepare(r->engine, &s, &draw, *count);
        if (error != POULSBACK_PREPARE_NO_FIT || *count == 1)
            break;
        *count /= 2;
    }
    *band = quads.band;
    return error ? error
                 : poulsback_video_draws(r->engine, &s, &draw, *count, band_vertices, &quads);
}

/* Whether the WIDTH x HEIGHT boxes at SX, SY and at X, Y of one pixmap share a pixel. */
static bool copy_overlaps(int sx, int sy, int x, int y, int width, int height)
{
    return abs(sx - x) < width && abs(sy - y) < height;
}

/* The order of the tiles that reads each pixel of Q before it is written, 0 where none is both. The
 * rows go against the move, and in a row the columns do. */
static uint32_t copy_order(const struct poulsback_render *r, const struct poulsback_render_rect *q)
{
    const int sx = (int)q->tc[0][0][0], sy = (int)q->tc[0][0][1];
    if (r->sampled[0] != r->target || !copy_overlaps(sx, sy, q->dx, q->dy, q->width, q->height))
        return 0;
    return POULSBACK_FRAME_ORDERED | (q->dx > sx ? POULSBACK_FRAME_FROM_RIGHT : 0u) |
           (q->dy > sy ? POULSBACK_FRAME_FROM_BOTTOM : 0u);
}

/* A copy alone as a job that has no draw and writes the copy's pixels only
 * (docs/internals/xorg.md#without-a-2d-core). */
static struct poulsback_frame_copy copy_of(const struct poulsback_render *r,
                                           struct poulsback_render_band *band)
{
    const struct poulsback_render_rect *q = &r->rect[0];
    const struct sgx535_texture_layout *from = &r->layout[0];
    const struct poulsback_pixmap *source = exaGetPixmapDriverPrivate(r->sampled[0]);
    const float w = (float)from->width, h = (float)from->height;
    *band = (struct poulsback_render_band){q->dx, q->dy, (uint32_t)q->width, (uint32_t)q->height};
    return (struct poulsback_frame_copy){.sample = {.words = r->texture[0],
                                                    .uv = {q->tc[0][0][0] / w, q->tc[0][1][0] / w,
                                                           q->tc[0][0][1] / h, q->tc[0][1][1] / h}},
                                         .source = source->handle,
                                         .width = band->width,
                                         .height = band->height,
                                         .order = copy_order(r, q)};
}

static int batch(struct poulsback *pb, uint32_t first, uint32_t *count,
                 enum poulsback_publication *publication)
{
    struct poulsback_render *r = pb->render;
    struct poulsback_render_band band;
    struct poulsback_frame_copy copy = {0};
    int error = 0;
    if (r->alone)
        copy = copy_of(r, &band);
    else
        error = batch_draws(pb, first, count, &band);
    const PixmapPtr job = job_target(r);
    struct poulsback_pixmap *d = exaGetPixmapDriverPrivate(job);
    /* Every operand gets its dma-buf before the job is submitted (poulsback_exa_export). */
    for (unsigned t = 0; t < RENDER_SAMPLERS && !error; t++)
        if (r->sampled[t])
            error = -poulsback_exa_export(pb, exaGetPixmapDriverPrivate(r->sampled[t]));
    if (!error)
        error = -poulsback_exa_export(pb, d);
    if (error) { /* not submitted: a dma-buf exported for it goes back */
        for (unsigned t = 0; t < RENDER_SAMPLERS; t++)
            if (r->sampled[t]) {
                struct poulsback_pixmap *p = exaGetPixmapDriverPrivate(r->sampled[t]);
                if (!p->pending)
                    poulsback_exa_idle(p);
            }
        if (!d->pending)
            poulsback_exa_idle(d);
        return error;
    }
    const uint64_t skip = (uint64_t)band.y * (uint32_t)job->devKind + (uint32_t)band.x * 4u;
    const struct poulsback_engine_buffer target = {.handle = d->handle,
                                                   .stride = (uint32_t)job->devKind,
                                                   .gpu_va = d->gpu_va + skip,
                                                   .size = d->size - skip,
                                                   .column = (uint32_t)band.x};
    struct pipe_fence_handle *completion = NULL;
    error = r->alone
                ? poulsback_engine_submit_copy(r->engine, &copy, &target, &completion, publication)
                : poulsback_engine_submit(r->engine, &target, NULL, &completion, publication);
    if (*publication != POULSBACK_PUBLICATION_NOT && r->active)
        r->submitted++;
    poulsback_fence_reference(&completion, NULL);
    if (*publication != POULSBACK_PUBLICATION_NOT) {
        /* X does not wait: the BOs' fences order later 2D jobs and CPU accesses, and a job that
         * fails shows as -EIO at a later slot wait. One of unknown outcome may still run. */
        for (unsigned t = 0; t < RENDER_SAMPLERS; t++)
            if (r->sampled[t])
                ((struct poulsback_pixmap *)exaGetPixmapDriverPrivate(r->sampled[t]))->pending =
                    TRUE;
        d->pending = TRUE;
    }
    if (!error) {
        if (!r->active) {
            r->quad_jobs++;
            r->copy_jobs += r->alone;
        } else {
            r->completed++;
            r->quads += *count;
            if (r->program->op == PictOpSrc || r->program->op == PictOpOver)
                r->op_quads[r->program->op == PictOpOver ? SGX535_RENDER_OVER
                                                         : SGX535_RENDER_SRC] += *count;
            r->masked += r->program->key.mask == SGX535_RENDER_MASK_A8 ? *count : 0;
            r->inside_quads += r->program != r->coverage ? *count : 0;
        }
        d->generation++;
        if (r->alone)
            POULSBACK_TRACE("Render: submitted a copy without a draw, %u x %u at %d, %d\n",
                            copy.width, copy.height, band.x, band.y);
        else
            POULSBACK_TRACE("Render: submitted variant %llu op %u mask %u, %u quads\n",
                            (unsigned long long)(uintptr_t)r->program, (unsigned)r->program->op,
                            r->program->key.mask, *count);
    }
    return error;
}

/* EXA's coordinates are the pixmap's, fbComposite's the drawable's. */
static int drawable_offset(PicturePtr picture, PixmapPtr pixmap, Bool y)
{
    if (!picture || !picture->pDrawable)
        return 0;
    int offset = y ? picture->pDrawable->y : picture->pDrawable->x;
#ifdef COMPOSITE
    if (picture->pDrawable->type == DRAWABLE_WINDOW)
        offset -= y ? pixmap->screen_y : pixmap->screen_x;
#else
    (void)pixmap;
#endif
    return offset;
}

static void fallback(struct poulsback_render *r, uint32_t first, uint32_t count)
{
    /* Source, mask, destination. */
    const PixmapPtr pixmap[3] = {r->sampled[0], r->sampled[1], r->target};
    void *hidden[3];
    int offset[3][2];
    for (unsigned t = 0; t < 3; t++) {
        hidden[t] = NULL;
        if (pixmap[t] && (t != 1 || pixmap[1] != pixmap[0]))
            hidden[t] = poulsback_exa_cpu_access(pixmap[t], t == 2);
        for (unsigned axis = 0; axis < 2; axis++)
            offset[t][axis] = drawable_offset(r->picture[t], pixmap[t], axis != 0);
    }
    for (uint32_t i = first; i < first + count; i++) {
        const struct poulsback_render_rect *q = &r->rect[i];
        fbComposite((CARD8)(r->twod == POULSBACK_2D_COPY   ? PictOpSrc
                            : r->twod == POULSBACK_2D_OVER ? PictOpOver
                                                           : r->program->op),
                    r->picture[0], r->picture[1], r->picture[2], q->sx - offset[0][0],
                    q->sy - offset[0][1], q->mx - offset[1][0], q->my - offset[1][1],
                    q->dx - offset[2][0], q->dy - offset[2][1], q->width, q->height);
    }
    for (unsigned t = 0; t < 3; t++)
        if (pixmap[t] && (t != 1 || pixmap[1] != pixmap[0]))
            pixmap[t]->devPrivate.ptr = hidden[t];
}

/* The percentage of the source's pixel groups that pixman's Over blends, from samples spread over
 * the rectangles by their area. pixman's SSE2 combine takes the destination's aligned groups of
 * four pixels, and skips a group that is transparent and copies one that is opaque. A format this
 * does not read counts as 100. The source is an idle WB pixmap here, so reading it waits for
 * nothing. */
#define BLEND_SAMPLES 256u
static Bool pixel_group_blends(const uint8_t *row, unsigned bytes, uint32_t pw, Bool repeats,
                               int64_t x)
{
    uint32_t pixels[4];
    if (!repeats)
        x = x<0 ? 0 : x>(int64_t) pw - 4 ? (int64_t)pw - 4 : x;
    for (unsigned i = 0; i < 4; i++) {
        const int64_t at = (x + i) % (int64_t)pw;
        const uint8_t *pixel = row + (size_t)(at < 0 ? at + pw : at) * bytes;
        pixels[i] =
            bytes == 1 ? (uint32_t)*pixel << 24 : ((const uint32_t *)(const void *)pixel)[0];
    }
    return poulsback_route_group_blends(pixels);
}

static unsigned blend_pct(const struct poulsback_render *r, uint32_t total)
{
    const PixmapPtr source = r->sampled[0];
    const uint32_t pw = source->drawable.width, ph = source->drawable.height;
    const unsigned bytes = r->picture[0]->format == PICT_a8r8g8b8 ? 4
                           : r->picture[0]->format == PICT_a8     ? 1
                                                                  : 0;
    if (!bytes || pw < 4)
        return 100;
    void *hidden = poulsback_exa_expose(source);
    const uint8_t *base = source->devPrivate.ptr;
    const Bool repeats = r->picture[0]->repeat;
    uint64_t seen = 0, blends = 0;
    if (repeats && pw % 4 == 0 && (uint64_t)pw * ph <= 4 * BLEND_SAMPLES) {
        uint64_t weight[4] = {0, 0, 0, 0};
        for (uint32_t i = 0; i < total; i++) {
            const struct poulsback_render_rect *q = &r->rect[i];
            weight[(unsigned)(q->sx - q->dx) & 3u] += (uint64_t)q->width * q->height;
            seen += (uint64_t)q->width * q->height;
        }
        for (unsigned shift = 0; shift < 4; shift++) {
            unsigned groups = 0;
            for (uint32_t y = 0; weight[shift] && y < ph; y++)
                for (uint32_t x = 0; x < pw; x += 4)
                    groups += pixel_group_blends(base + (size_t)y * source->devKind, bytes, pw,
                                                 TRUE, shift + x);
            blends += weight[shift] * groups;
        }
        seen *= (pw / 4) * ph;
    } else {
        uint64_t end[POULSBACK_FRAME_WINDOW_DRAWS];
        uint64_t area = 0;
        for (uint32_t i = 0; i < total; i++)
            end[i] = area += (uint64_t)r->rect[i].width * r->rect[i].height;
        for (unsigned k = 0; k < BLEND_SAMPLES; k++) {
            const uint64_t at = poulsback_route_sample_pick(k, area);
            uint32_t i = 0, u, v;
            while (end[i] <= at)
                i++;
            const struct poulsback_render_rect *q = &r->rect[i];
            poulsback_route_sample_point(k, q->width, q->height, &u, &v);
            int64_t y = ((int64_t)q->sy + v) % ph;
            if (y < 0)
                y += ph;
            blends += pixel_group_blends(base + (size_t)y * source->devKind, bytes, pw, repeats,
                                         (int64_t)q->sx + u - ((unsigned)(q->dx + u) & 3u));
            seen++;
        }
    }
    source->devPrivate.ptr = hidden;
    return (blends * 100u + seen / 2) / seen;
}

/* The operands, source (bit 0) and mask (bit 1), whose None read has a Pad twin. */
static unsigned twin_operands(const struct poulsback_render *r)
{
    const struct sgx535_render_key *k = &r->coverage->key;
    const bool in[2] = {true, true};
    const struct sgx535_render_key twin = sgx535_render_key_inside(k, in);
    return (twin.source_repeat != k->source_repeat ? 1u : 0u) |
           (twin.mask_repeat != k->mask_repeat ? 2u : 0u);
}

/* Which of rectangle I's operands with a twin it reads inside their edges only. */
static unsigned inside_of(const struct poulsback_render *r, uint32_t i)
{
    const struct poulsback_render_rect *q = &r->rect[i];
    const int origin[2][2] = {{q->sx, q->sy}, {q->mx, q->my}};
    const unsigned twins = twin_operands(r);
    unsigned in = 0;
    for (unsigned t = 0; t < 2; t++)
        if ((twins >> t & 1u) && r->sampled[t] &&
            sgx535_render_footprint_inside(origin[t][0], origin[t][1], q->width, q->height,
                                           r->layout[t].width, r->layout[t].height))
            in |= 1u << t;
    return in;
}

/* Whether the GPU draws the collected rectangles faster than fb, by the route table. The source is
 * sampled only when the table's price for a source that blends everywhere already says GPU. */
static Bool gpu_wins(struct poulsback_render *r, uint32_t total)
{
    uint64_t px = 0;
    const unsigned twins = twin_operands(r);
    Bool all_inside = TRUE;
    for (uint32_t i = 0; i < total; i++) {
        px += (uint64_t)r->rect[i].width * (uint64_t)r->rect[i].height;
        all_inside = all_inside && inside_of(r, i) == twins;
    }
    /* Drawn inside throughout, a job costs its twin's time; a mixed one is priced as the dearer
     * coverage job. */
    const enum poulsback_route_class route =
        all_inside ? poulsback_route_inside(r->route) : r->route;
    /* A staged composite's jobs are its tiles', at most the extent's width. */
    struct poulsback_render_box extent;
    const uint64_t width =
        r->staged && poulsback_render_extent(r->rect, total, r->target->drawable.width,
                                             r->target->drawable.height, &extent)
            ? (uint64_t)(extent.x2 - extent.x1)
            : (uint64_t)r->target->drawable.width;
    const uint64_t band = (uint64_t)band_of(r, 0, total).height * width;
    const struct poulsback_pixmap *t = exaGetPixmapDriverPrivate(r->target);
    if (t && t->promoted) {
        const bool gpu = poulsback_route_gpu_promoted(route, r->must_gpu, px, band, total);
        if (!gpu && poulsback_route_gpu(route, r->must_gpu, px, band, total))
            r->promoted_fb++;
        if (!gpu)
            return FALSE;
        r->promoted_gpu[!r->must_gpu]++;
        if (!r->must_gpu && px > r->promoted_gpu_px_max)
            r->promoted_gpu_px_max = px;
    } else if (!poulsback_route_gpu(route, r->must_gpu, px, band, total)) {
        return FALSE;
    }
    if (r->must_gpu || !poulsback_route_data_dependent(route))
        return TRUE;
    return poulsback_route_gpu_data(route, px, band, blend_pct(r, total));
}

/* Submits rectangles FIRST up to TOTAL and returns the end of those drawn. The rest are known not
 * to be submitted, and the caller may draw them another way, unless r->unknown is set: the batch
 * after the drawn ones may be on the GPU. r->held: the GPU is lost and the engine stays. */
static uint32_t flush_gpu(struct poulsback *pb, uint32_t first, uint32_t total)
{
    struct poulsback_render *r = pb->render;
    for (uint32_t retried = 0; first < total;) {
        uint32_t count = total - first;
        enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
        int error = batch(pb, first, &count, &publication);
        const Bool known = publication == POULSBACK_PUBLICATION_NOT && !r->held;
        if (known && pb->accel && (error == -ENOMEM || error == -ENOSPC) && !retried++) {
            /* Capacity: wait for the GPU's work, which releases what the kernel holds for it, and
             * submit once more. */
            poulsback_engine_abort(r->engine);
            error = poulsback_engine_idle(r->engine);
            if (!error)
                continue;
        }
        if (error) {
            /* -EIO is the GPU's loss and -ENODEV a device gone. Any other error known not to have
             * submitted is a refusal: acceleration stays on. */
            if (known && (!pb->accel || (error != -EIO && error != -ENODEV))) {
                poulsback_engine_abort(r->engine);
            } else {
                r->held = TRUE;
                r->unknown = publication != POULSBACK_PUBLICATION_NOT;
                poulsback_exa_lost(pb, error < 0 ? -error : EIO);
            }
            break;
        }
        first += count;
    }
    return first;
}

/* Picks the program for rectangles whose operands in IN read inside their edges only. Repeat None
 * is transparent outside the picture, which its program tests at every pixel; inside, the Pad twin
 * gives the same bytes without the test. FALSE: no fragment program to draw with. */
static Bool inside(struct poulsback_render *r, unsigned in)
{
    const bool operand[2] = {(in & 1u) != 0, (in & 2u) != 0};
    const struct sgx535_render_key key = sgx535_render_key_inside(&r->coverage->key, operand);
    struct render_program *p = r->coverage;
    if (memcmp(&key, &p->key, sizeof(key)) && !(p = program(r, r->coverage->op, &key))) {
        r->inside_kept++;
        p = r->coverage;
    }
    if (p == r->program)
        return TRUE;
    r->program = p;
    if (fragment(r))
        return TRUE;
    r->program = r->coverage;
    return fragment(r);
}

/* The first TOTAL rectangles in their order, as runs of the same inside reads, so one rectangle
 * past an edge keeps only its own run on the coverage program. Returns the end of those drawn
 * (flush_gpu). */
static uint32_t draw_runs(struct poulsback *pb, uint32_t total)
{
    struct poulsback_render *r = pb->render;
    for (uint32_t first = 0, end; first < total; first = end) {
        const unsigned in = inside_of(r, first);
        for (end = first + 1; end < total && inside_of(r, end) == in; end++)
            ;
        r->runs += first != 0;
        const uint32_t drawn = inside(r, in) ? flush_gpu(pb, first, end) : first;
        if (drawn < end)
            return drawn;
    }
    return total;
}

/* A stage of at least WIDTH x HEIGHT at the target's depth. It only grows, in steps of 64
 * pixels. */
static Bool stage_of(struct poulsback_render *r, PixmapPtr target, int width, int height)
{
    ScreenPtr screen = target->drawable.pScreen;
    PixmapPtr stage = r->stage;
    if (stage && stage->drawable.depth == target->drawable.depth &&
        stage->drawable.width >= width && stage->drawable.height >= height)
        return TRUE;
    if (stage && stage->drawable.depth == target->drawable.depth) {
        width = max(width, stage->drawable.width);
        height = max(height, stage->drawable.height);
    }
    if (stage)
        dixDestroyPixmap(stage, 0);
    width = min((width + 63) & ~63, POULSBACK_VIDEO_TARGET_MAX);
    height = min((height + 63) & ~63, POULSBACK_VIDEO_TARGET_MAX);
    r->stage = screen->CreatePixmap(screen, width, height, target->drawable.depth, 0);
    r->stage_priv = r->stage ? exaGetPixmapDriverPrivate(r->stage) : NULL;
    if (r->stage_priv && poulsback_render_target_fits(r->core, r->stage, r->stage_priv) &&
        poulsback_exa_copies(r->stage))
        return TRUE;
    if (r->stage)
        dixDestroyPixmap(r->stage, 0);
    r->stage = NULL;
    r->stage_priv = NULL;
    return FALSE;
}

/* What poulsback_render_staged calls. */
static bool staged_stage(void *user, int width, int height)
{
    struct poulsback_render *r = ((struct poulsback *)user)->render;
    return stage_of(r, r->target, width, height);
}

static bool staged_copy(void *user, bool back, const struct poulsback_render_box *box)
{
    struct poulsback *pb = user;
    struct poulsback_render *r = pb->render;
    const int width = box->x2 - box->x1, height = box->y2 - box->y1;
    return back
               ? poulsback_exa_copy(pb, r->stage, r->target, 0, 0, box->x1, box->y1, width, height)
               : poulsback_exa_copy(pb, r->target, r->stage, box->x1, box->y1, 0, 0, width, height);
}

static uint32_t staged_draw(void *user, struct poulsback_render_rect *parts, uint32_t n, int ox,
                            int oy)
{
    struct poulsback *pb = user;
    struct poulsback_render *r = pb->render;
    r->rect = parts;
    r->stage_on = TRUE;
    r->stage_x = ox;
    r->stage_y = oy;
    const uint32_t drawn = draw_runs(pb, n);
    r->stage_on = FALSE;
    r->rect = r->rects;
    return drawn;
}

static void staged_fallback(void *user, struct poulsback_render_rect *parts, uint32_t first,
                            uint32_t count)
{
    struct poulsback_render *r = ((struct poulsback *)user)->render;
    r->rect = parts;
    fallback(r, first, count);
    r->rect = r->rects;
    r->refused += count;
}

static bool staged_held(void *user)
{
    return ((struct poulsback *)user)->render->held;
}

static const struct poulsback_render_stage_ops staged_ops = {staged_stage, staged_copy, staged_draw,
                                                             staged_fallback, staged_held};

/* Whether the 2D core draws the collected Overs faster than fb: its cost has no band. */
static Bool twod_wins(const struct poulsback_render *r, uint32_t total)
{
    uint64_t px = 0;
    for (uint32_t i = 0; i < total; i++)
        px += (uint64_t)r->rect[i].width * (uint64_t)r->rect[i].height;
    const struct poulsback_pixmap *t = exaGetPixmapDriverPrivate(r->target);
    return (t->promoted ? poulsback_route_gpu_promoted : poulsback_route_gpu)(r->route, r->must_gpu,
                                                                              px, 0, total) &&
           (r->must_gpu || poulsback_route_gpu_data(r->route, px, 0, blend_pct(r, total)));
}

/* Adds the collected rectangles to X's open 2D job. A turned copy's Repeat None would write zeros
 * where the rectangle reads outside the source; fb draws such a one. */
static void draw_twod(struct poulsback *pb, uint32_t total)
{
    struct poulsback_render *r = pb->render;
    const PixmapPtr source = r->sampled[0];
    if (!r->must_gpu && !twod_wins(r, total)) {
        fallback(r, 0, total);
        r->gated += total;
        return;
    }
    for (uint32_t i = 0; i < total; i++) {
        const struct poulsback_render_rect *q = &r->rect[i];
        const BoxRec box = {q->dx, q->dy, q->dx + q->width, q->dy + q->height};
        int x = q->sx, y = q->sy;
        if (r->twod_flags) {
            poulsback_copy_turned_from((const int32_t (*)[3])r->picture[0]->transform->matrix,
                                       q->width, q->height, &x, &y);
            if (x < 0 || y < 0 || x + q->width > source->drawable.width ||
                y + q->height > source->drawable.height) {
                fallback(r, i, 1);
                r->gated++;
                continue;
            }
        }
        poulsback_exa_transfer(pb, source, r->target, r->twod, r->twod_flags, &box, x, y);
        r->twod_quads[r->twod == POULSBACK_2D_OVER]++;
    }
}

static void poulsback_render_flush(struct poulsback *pb)
{
    struct poulsback_render *r = pb->render;
    if (!r || !r->count)
        return;
    uint32_t total = r->count;
    r->count = 0;
    if (r->twod) {
        draw_twod(pb, total);
        return;
    }
    if (!gpu_wins(r, total)) {
        /* Nothing was submitted, and the engine holds nothing to abort. */
        fallback(r, 0, total);
        r->gated += total;
        return;
    }
    if (r->staged) {
        struct poulsback_render_staged counts = {0, 0, 0};
        poulsback_render_staged(&staged_ops, pb, r->rects, total, r->parts,
                                r->target->drawable.width, r->target->drawable.height, &counts);
        r->staged_tiles += counts.tiles;
        r->staged_quads += counts.quads;
        return;
    }
    const uint32_t drawn = draw_runs(pb, total);
    if (drawn < total && !r->held) {
        fallback(r, drawn, total - drawn);
        r->refused += total - drawn;
    }
}

static void Composite(PixmapPtr dst, int sx, int sy, int mx, int my, int dx, int dy, int width,
                      int height)
{
    struct poulsback *pb = pb_of(xf86ScreenToScrn(dst->drawable.pScreen));
    struct poulsback_render *r = pb->render;
    if (width <= 0 || height <= 0 || !r->active || r->held)
        return;
    if (r->count == POULSBACK_FRAME_WINDOW_DRAWS)
        poulsback_render_flush(pb);
    if (r->held)
        return;
    /* EXA leaves the origin of an operand without a drawable (a solid fill) uninitialised, and
     * fbComposite draws nothing from an origin out of range. Record 0 for it. */
    if (!r->sampled[0])
        sx = sy = 0;
    if (!r->sampled[1])
        mx = my = 0;
    const int origin[2][2] = {{sx, sy}, {mx, my}};
    struct poulsback_render_rect *q = &r->rects[r->count++];
    *q = (struct poulsback_render_rect){sx, sy, mx, my, dx, dy, width, height};
    for (unsigned t = 0; t < 2; t++)
        for (unsigned axis = 0; axis < 2; axis++) {
            q->tc[t][0][axis] = (float)origin[t][axis];
            q->tc[t][1][axis] = (float)(origin[t][axis] + (axis ? height : width));
        }
}

static void DoneComposite(PixmapPtr dst)
{
    struct poulsback *pb = pb_of(xf86ScreenToScrn(dst->drawable.pScreen));
    poulsback_render_flush(pb);
    pb->render->active = pb->render->staged = FALSE;
    pb->render->twod = pb->render->twod_flags = 0;
    memset(pb->render->picture, 0, sizeof(pb->render->picture));
    memset(pb->render->sampled, 0, sizeof(pb->render->sampled));
    pb->render->target = NULL;
}

/* Sampler T's texel format: planes and NV12's luma U8, NV12's chroma U8U8, a packed frame
 * B8G8R8A8. */
static enum sgx535_texel_format video_texel(uint8_t source, unsigned t)
{
    if (source == SGX535_RENDER_YUV_NV12)
        return t ? SGX535_TEXEL_U8U8 : SGX535_TEXEL_U8;
    return source == SGX535_RENDER_YUV_PLANAR ? SGX535_TEXEL_U8 : SGX535_TEXEL_B8G8R8A8_UNORM;
}

/* Whether one job can read QUAD's pixels in SOURCE and write them in TARGET: both hold them, and no
 * pixel is read and written, or CORE orders the job's tiles (copy_order). */
static Bool copy_alone(enum sgx_use_core core, PixmapPtr source, PixmapPtr target,
                       const struct poulsback_video_quad *q)
{
    const int sx = (int)q->tc[0][0], sy = (int)q->tc[0][1];
    return sx >= 0 && sy >= 0 && q->x >= 0 && q->y >= 0 && q->width > 0 && q->height > 0 &&
           q->width <= source->drawable.width - sx && q->height <= source->drawable.height - sy &&
           q->width <= target->drawable.width - q->x &&
           q->height <= target->drawable.height - q->y &&
           (source != target || sgx_frame_core_of(core)->orders_tiles ||
            !copy_overlaps(sx, sy, q->x, q->y, q->width, q->height));
}

/* QUADS onto TARGET with KEY's program and PictOpSrc, from the pixmaps its samplers read (PLANES;
 * NULL: unused), outside a composite and with no route table. X's open job must not name an operand.
 * Returns how many leading quads were drawn, as flush_gpu does. *JOBS counts the jobs accepted.
 * COPIES: the quads hand on the words of planes[0] as they are; one of them alone needs no draw. */
static uint32_t draw_quads(struct poulsback *pb, const struct sgx535_render_key *key, Bool copies,
                           PixmapPtr const planes[RENDER_SAMPLERS], PixmapPtr target,
                           const struct poulsback_video_quad *quad, uint32_t count,
                           unsigned long *jobs)
{
    struct poulsback_render *r = pb->render;
    struct poulsback_pixmap *d = exaGetPixmapDriverPrivate(target);
    uint32_t first = 0;
    if (!r || !pb->accel || r->held || !poulsback_render_target_fits(r->core, target, d))
        return 0;
    const Bool alone = copies && count == 1 && copy_alone(r->core, planes[0], target, quad);
    for (unsigned t = 0; t < RENDER_SAMPLERS; t++) {
        if (!planes[t])
            continue;
        struct poulsback_pixmap *p = exaGetPixmapDriverPrivate(planes[t]);
        /* copy_alone has compared the places in one pixmap, not in two that share a buffer */
        if (!p || (p->handle == d->handle && !(alone && planes[t] == target)) ||
            !texture(r, planes[t], video_texel(key->source, t), &r->layout[t], &r->texture[t]))
            return 0;
    }
    poulsback_exa_settle(target);
    if (!alone && !(r->program = program(r, PictOpSrc, key)))
        return 0;
    if (!r->engine && poulsback_engine_create(pb->fd, &r->engine))
        return 0;
    memcpy(r->sampled, planes, sizeof(r->sampled));
    r->target = target;
    r->alone = alone;
    if (alone || fragment(r)) {
        while (first < count) {
            const uint32_t n = min(count - first, POULSBACK_FRAME_WINDOW_DRAWS);
            for (uint32_t i = 0; i < n; i++) {
                const struct poulsback_video_quad *q = &quad[first + i];
                r->rects[i] = (struct poulsback_render_rect){
                    .dx = q->x, .dy = q->y, .width = q->width, .height = q->height};
                memcpy(r->rects[i].tc[0], q->tc, sizeof(q->tc));
            }
            const unsigned long accepted = r->quad_jobs;
            const uint32_t drawn = flush_gpu(pb, 0, n);
            *jobs += r->quad_jobs - accepted;
            first += drawn;
            if (drawn < n)
                break;
        }
    }
    memset(r->sampled, 0, sizeof(r->sampled));
    r->target = NULL;
    r->alone = FALSE;
    return first;
}

static Bool in_open_job(PixmapPtr pixmap)
{
    const struct poulsback_pixmap *priv = pixmap ? exaGetPixmapDriverPrivate(pixmap) : NULL;
    return priv && poulsback_exa_queued(priv);
}

uint32_t poulsback_render_video(struct poulsback *pb, uint8_t source, uint8_t matrix,
                                PixmapPtr const planes[POULSBACK_VIDEO_PLANES], PixmapPtr target,
                                const struct poulsback_video_quad *quad, uint32_t count,
                                unsigned long *jobs)
{
    const struct sgx535_render_key key = {.op = SGX535_RENDER_SRC,
                                          .source = source,
                                          .source_repeat = SGX535_RENDER_PAD,
                                          .target_opaque = 1,
                                          .matrix = matrix};
    Bool in_job = in_open_job(target);
    for (unsigned t = 0; t < RENDER_SAMPLERS; t++)
        in_job |= in_open_job(planes[t]);
    if (in_job)
        poulsback_exa_flush(pb);
    return draw_quads(pb, &key, FALSE, planes, target, quad, count, jobs);
}

/* A box of WIDTH x HEIGHT at X, Y from the texels at SX, SY. */
static struct poulsback_video_quad copy_quad(const struct poulsback_2d_rect *box, int x, int y,
                                             int sx, int sy)
{
    const int width = (int)box->width, height = (int)box->height;
    return (struct poulsback_video_quad){
        x, y, width, height, {{(float)sx, (float)sy}, {(float)(sx + width), (float)(sy + height)}}};
}

uint32_t poulsback_render_copy(struct poulsback *pb, PixmapPtr src, PixmapPtr dst,
                               const struct poulsback_2d_op *ops, uint32_t count,
                               unsigned long *jobs)
{
    /* The word goes over whole: an ARGB source onto a target with alpha, whatever the depths. */
    static const struct sgx535_render_key key = {
        .op = SGX535_RENDER_SRC, .source = SGX535_RENDER_ARGB, .source_repeat = SGX535_RENDER_PAD};
    struct poulsback_render *r = pb->render;
    struct poulsback_video_quad quad[POULSBACK_2D_MAX_OPS];
    uint32_t done = 0;
    if (!r)
        return 0;
    if (src != dst) {
        for (uint32_t i = 0; i < count; i++)
            quad[i] =
                copy_quad(&ops[i].rect, ops[i].rect.x, ops[i].rect.y, ops[i].src_x, ops[i].src_y);
        done =
            draw_quads(pb, &key, TRUE, (PixmapPtr[RENDER_SAMPLERS]){src}, dst, quad, count, jobs);
    } else {
        /* A copy that reads pixels it writes goes through the stage, unless the core orders a job's
         * tiles. Each one goes before the next, which may read what it wrote. */
        for (; done < count; done++) {
            const struct poulsback_2d_op *o = &ops[done];
            quad[0] = copy_quad(&o->rect, o->rect.x, o->rect.y, o->src_x, o->src_y);
            if (copy_alone(r->core, dst, dst, &quad[0])) {
                if (!draw_quads(pb, &key, TRUE, (PixmapPtr[RENDER_SAMPLERS]){dst}, dst, quad, 1,
                                jobs))
                    break;
                continue;
            }
            quad[0] = copy_quad(&o->rect, 0, 0, o->src_x, o->src_y);
            quad[1] = copy_quad(&o->rect, o->rect.x, o->rect.y, 0, 0);
            if (!stage_of(r, dst, (int)o->rect.width, (int)o->rect.height) ||
                !draw_quads(pb, &key, TRUE, (PixmapPtr[RENDER_SAMPLERS]){dst}, r->stage, &quad[0],
                            1, jobs) ||
                !draw_quads(pb, &key, TRUE, (PixmapPtr[RENDER_SAMPLERS]){r->stage}, dst, &quad[1],
                            1, jobs))
                break;
        }
    }
    return r->unknown ? count : done;
}

uint32_t poulsback_render_fill(struct poulsback *pb, PixmapPtr dst,
                               const struct poulsback_2d_op *ops, uint32_t count,
                               unsigned long *jobs)
{
    /* The word goes over whole, as in a copy. */
    static const struct sgx535_render_key key = {.op = SGX535_RENDER_SRC,
                                                 .source = SGX535_RENDER_SOLID};
    struct poulsback_render *r = pb->render;
    struct poulsback_video_quad quad[POULSBACK_2D_MAX_OPS];
    if (!r)
        return 0;
    for (uint32_t i = 0; i < count; i++)
        quad[i] = copy_quad(&ops[i].rect, ops[i].rect.x, ops[i].rect.y, 0, 0);
    r->solid = ops->pixel;
    const uint32_t done =
        draw_quads(pb, &key, FALSE, (PixmapPtr[RENDER_SAMPLERS]){NULL}, dst, quad, count, jobs);
    return r->unknown ? count : done;
}

Bool poulsback_render_jobs_failed(struct poulsback *pb)
{
    struct poulsback_render *r = pb->render;
    if (pb->lost || !r || !r->engine)
        return pb->lost;
    const int error = poulsback_engine_idle(r->engine);
    if (error) {
        r->held = TRUE;
        poulsback_exa_lost(pb, -error);
    }
    return error != 0;
}

/* A shape's mask is zero outside the shape, so an operator for which a zero source still changes
 * the destination writes the whole clip. EXA's shape code composites only inside the shape's
 * bounds, and without a mask format it re-anchors the source at each shape's first vertex. Both
 * cases go to fb. */
static Bool shape_unbounded(CARD8 op)
{
    if (op >= PictOpConjointMinimum && op <= PictOpConjointMaximum)
        op -= PictOpConjointMinimum;
    else if (op >= PictOpDisjointMinimum && op <= PictOpDisjointMaximum)
        op -= PictOpDisjointMinimum;
    switch (op) {
    case PictOpClear:
    case PictOpSrc:
    case PictOpIn:
    case PictOpInReverse:
    case PictOpOut:
    case PictOpAtopReverse:
        return TRUE;
    default:
        return FALSE;
    }
}

struct shape_access {
    PixmapPtr pixmap[6];
    void *hidden[6];
    unsigned count;
};

static void shape_expose(struct shape_access *a, PicturePtr picture, Bool write)
{
    if (!picture || !picture->pDrawable)
        return;
    DrawablePtr drawable = picture->pDrawable;
    PixmapPtr pixmap = drawable->type == DRAWABLE_WINDOW
                           ? drawable->pScreen->GetWindowPixmap((WindowPtr)drawable)
                           : (PixmapPtr)drawable;
    for (unsigned i = 0; i < a->count; i++)
        if (a->pixmap[i] == pixmap)
            return; /* The destination was exposed first, for writing. */
    a->pixmap[a->count] = pixmap;
    a->hidden[a->count++] = poulsback_exa_cpu_access(pixmap, write);
}

static struct poulsback_render *shape_render(PicturePtr dst)
{
    return pb_of(xf86ScreenToScrn(dst->pDrawable->pScreen))->render;
}

/* FALSE, nothing exposed, when the request is EXA's; else exposes what fb needs. */
static Bool shape_begin(struct shape_access *a, CARD8 op, PictFormatPtr format, PicturePtr src,
                        PicturePtr dst)
{
    if (format && !shape_unbounded(op))
        return FALSE;
    a->count = 0;
    shape_expose(a, dst, TRUE);
    shape_expose(a, dst->alphaMap, TRUE);
    shape_expose(a, src, FALSE);
    shape_expose(a, src->alphaMap, FALSE);
    return TRUE;
}

static void shape_end(struct shape_access *a, PicturePtr dst)
{
    while (a->count--)
        a->pixmap[a->count]->devPrivate.ptr = a->hidden[a->count];
    shape_render(dst)->shapes++;
}

#define SHAPE_WRAPPER(name, type, saved, fb_draw)                                                  \
    static void name(CARD8 op, PicturePtr src, PicturePtr dst, PictFormatPtr format, INT16 sx,     \
                     INT16 sy, int count, type *list)                                              \
    {                                                                                              \
        struct poulsback_render *r = shape_render(dst);                                            \
        struct shape_access access;                                                                \
        if (!r->fb_draw || !shape_begin(&access, op, format, src, dst)) {                          \
            r->saved(op, src, dst, format, sx, sy, count, list);                                   \
            return;                                                                                \
        }                                                                                          \
        r->fb_draw(op, src, dst, format, sx, sy, count, list);                                     \
        shape_end(&access, dst);                                                                   \
    }
SHAPE_WRAPPER(ShapeTrapezoids, xTrapezoid, trapezoids, fb_trapezoids)
SHAPE_WRAPPER(Triangles, xTriangle, triangles, fb_triangles)

_Static_assert(sizeof(xTrapezoid) == sizeof(struct poulsback_trap) &&
                   offsetof(xTrapezoid, left) == offsetof(struct poulsback_trap, left_x1) &&
                   offsetof(xTrapezoid, right) == offsetof(struct poulsback_trap, right_x1),
               "X's trapezoid is poulsback_render_trap.h's");

/* Through a scratch GC, so by EXA's hooks and Damage. FALSE, nothing drawn, without a GC or
 * memory. */
static Bool fill_region(DrawablePtr d, RegionPtr region, CARD32 pixel)
{
    const int n = RegionNumRects(region);
    if (n <= 0)
        return TRUE;
    xRectangle *rects = malloc(sizeof(*rects) * (size_t)n);
    GCPtr gc = rects ? GetScratchGC(d->depth, d->pScreen) : NULL;
    if (!gc) {
        free(rects);
        return FALSE;
    }
    ChangeGCVal values[2] = {{.val = GXcopy}, {.val = pixel}};
    ChangeGC(NULL, gc, GCFunction | GCForeground, values);
    ValidateGC(d, gc);
    const BoxRec *box = RegionRects(region);
    for (int i = 0; i < n; i++)
        rects[i] = (xRectangle){box[i].x1, box[i].y1, (CARD16)(box[i].x2 - box[i].x1),
                                (CARD16)(box[i].y2 - box[i].y1)};
    gc->ops->PolyFillRect(d, gc, n, rects);
    FreeScratchGC(gc);
    free(rects);
    return TRUE;
}

/* Draws a Src or Over trapezoid request in parts with pixman's pixels (poulsback_render_trap.h).
 * The parts are requests of their own, so Damage sees each. FALSE, nothing drawn, when no part
 * gains. Only for a pixmap that is not its own source: fb anchors the source of a window's
 * trapezoids at the window's place in its pixmap, mi and EXA at the window's origin, and a part
 * would read pixels an earlier one wrote. */
static Bool split_trapezoids(CARD8 op, PicturePtr src, PicturePtr dst, PictFormatPtr format,
                             INT16 sx, INT16 sy, int count, xTrapezoid *traps)
{
    struct poulsback_trap kept[POULSBACK_TRAP_SPLIT_MAX];
    struct poulsback_trap_plan plan;
    const DrawablePtr from = src->pDrawable;
    if (!format || !poulsback_trap_mask_a8(format->format, format->depth) ||
        dst->pDrawable->type != DRAWABLE_PIXMAP || from == dst->pDrawable ||
        (from && from->type == DRAWABLE_WINDOW &&
         from->pScreen->GetWindowPixmap((WindowPtr)from) == (PixmapPtr)dst->pDrawable) ||
        dst->alphaMap || src->alphaMap || src->clientClip ||
        !poulsback_trap_plan(op, (const struct poulsback_trap *)traps, count, sx, sy, kept, &plan))
        return FALSE;
    struct poulsback_render *r = shape_render(dst);
    /* A solid colour is the same at any origin; at 0, 0 pixman never refuses it as out of range. */
    const Bool solid =
        !from && src->pSourcePict && src->pSourcePict->type == SourcePictTypeSolidFill;
    RegionRec rest;
    RegionNull(&rest);
    if (!RegionCopy(&rest, dst->pCompositeClip)) {
        RegionUninit(&rest);
        return FALSE;
    }
    BoxRec inside = {0, 0, 0, 0};
    if (plan.has_box)
        inside = (BoxRec){(short)plan.box.x1, (short)plan.box.y1, (short)plan.box.x2,
                          (short)plan.box.y2};
    /* pixman draws such a source onto ARGB as its colour, for Src and Over alike. */
    const Bool fill = plan.has_box && solid && dst->format == PICT_a8r8g8b8 &&
                      (op == PictOpSrc || src->pSourcePict->solidFill.fullcolor.alpha == 0xffffu);
    RegionRec region;
    if (plan.has_box) {
        RegionInit(&region, &inside, 1);
        const Bool ok = RegionSubtract(&rest, &rest, &region);
        RegionUninit(&region);
        if (!ok) {
            RegionUninit(&rest);
            return FALSE;
        }
        if ((fill || (op == PictOpSrc && solid)) && RegionNumRects(dst->pCompositeClip) == 1) {
            /* A solid Src or an opaque fill writes every pixel of the box within the clip and reads
             * none. */
            const BoxRec *clip = RegionRects(dst->pCompositeClip);
            const BoxRec written = {max(inside.x1, clip->x1), max(inside.y1, clip->y1),
                                    min(inside.x2, clip->x2), min(inside.y2, clip->y2)};
            poulsback_exa_settle_outside((PixmapPtr)dst->pDrawable, &written);
        }
    }
    /* The rest first: it touches no pixel of the box, and fb's CPU access for it would draw a fill
     * the box had postponed. */
    if (RegionNotEmpty(&rest) && plan.rest == POULSBACK_TRAP_REST_CLEAR &&
        fill_region(dst->pDrawable, &rest, 0)) {
        r->fill_clears++;
    } else if (RegionNotEmpty(&rest) && plan.rest != POULSBACK_TRAP_REST_NONE) {
        RegionPtr clip = dst->pCompositeClip;
        dst->pCompositeClip = &rest;
        if (plan.rest == POULSBACK_TRAP_REST_KEPT)
            ShapeTrapezoids(op, src, dst, format, (INT16)plan.kept_sx, (INT16)plan.kept_sy, plan.n,
                            (xTrapezoid *)kept);
        else
            CompositePicture(PictOpClear, src, NULL, dst, 0, 0, 0, 0, 0, 0, dst->pDrawable->width,
                             dst->pDrawable->height);
        dst->pCompositeClip = clip;
    }
    if (plan.has_box) {
        RegionInit(&region, &inside, 1);
        const Bool filled = fill && RegionIntersect(&region, &region, dst->pCompositeClip) &&
                            fill_region(dst->pDrawable, &region, src->pSourcePict->solidFill.color);
        RegionUninit(&region);
        if (!filled)
            CompositePicture(op, src, NULL, dst, solid ? 0 : (INT16)plan.box_sx,
                             solid ? 0 : (INT16)plan.box_sy, 0, 0, inside.x1, inside.y1,
                             (CARD16)(inside.x2 - inside.x1), (CARD16)(inside.y2 - inside.y1));
        r->fill_boxes += filled;
    }
    RegionUninit(&rest);
    r->split_traps++;
    r->split_boxes += plan.has_box;
    return TRUE;
}

static void Trapezoids(CARD8 op, PicturePtr src, PicturePtr dst, PictFormatPtr format, INT16 sx,
                       INT16 sy, int count, xTrapezoid *traps)
{
    if (!split_trapezoids(op, src, dst, format, sx, sy, count, traps))
        ShapeTrapezoids(op, src, dst, format, sx, sy, count, traps);
}

/* Whether the request writes every pixel of DST's pixmap, with no mask to thin it. */
static Bool whole_target(PicturePtr src, PicturePtr mask, PicturePtr dst, int dx, int dy, int width,
                         int height)
{
    const DrawablePtr d = dst->pDrawable;
    const int w = d->width, h = d->height;
    if (mask || d->type != DRAWABLE_PIXMAP || dst->alphaMap || src->alphaMap || src->clientClip ||
        src->pDrawable == d || (src->pDrawable && src->pDrawable->type != DRAWABLE_PIXMAP) ||
        dx > 0 || dy > 0 || dx + width < w || dy + height < h ||
        RegionNumRects(dst->pCompositeClip) != 1)
        return FALSE;
    const BoxRec *clip = RegionRects(dst->pCompositeClip);
    return clip->x1 <= 0 && clip->y1 <= 0 && clip->x2 >= w && clip->y2 >= h;
}

#define COORDINATE_MAX 16384

/* An opaque ARGB pixmap onto another ARGB one: pixman's Over and Src both give the source's pixels.
 * poulsback_exa_copy_region checks that the source holds the rectangle. */
static Bool opaque_picture(PicturePtr src, PicturePtr mask, PicturePtr dst)
{
    return !mask && src->pDrawable && src->pDrawable->type == DRAWABLE_PIXMAP &&
           dst->pDrawable->type == DRAWABLE_PIXMAP && src->format == PICT_a8r8g8b8 &&
           dst->format == PICT_a8r8g8b8 && !src->transform && !src->alphaMap && !dst->alphaMap &&
           !src->clientClip && filter_exact(src->filter) &&
           poulsback_exa_opaque((PixmapPtr)src->pDrawable);
}

/* Whether SRC is an xRGB pixmap with one texel for each pixel of DST's, its rows in order or
 * reversed; *TOP is the row DST's first one reads. pixman draws nothing for coordinates that leave
 * its 16 bits, so an origin near them is refused. */
static Bool opaque_texels(PicturePtr src, PicturePtr dst, int sx, int sy, int *top)
{
    const DrawablePtr s = src->pDrawable;
    const int w = dst->pDrawable->width, h = dst->pDrawable->height;
    int rows;
    if (!s || src->format != PICT_x8r8g8b8 || src->repeat || src->filter != PictFilterNearest ||
        s->width > COORDINATE_MAX || s->height > COORDINATE_MAX || sx < 0 || sx + w > s->width ||
        sy < -COORDINATE_MAX || sy + h > COORDINATE_MAX)
        return FALSE;
    *top = sy;
    if (!src->transform)
        return sy >= 0 && sy + h <= s->height;
    if (!poulsback_copy_flips((const int32_t (*)[3])src->transform->matrix, &rows))
        return FALSE;
    *top = rows - 1 - sy;
    return *top < s->height && *top - h >= -1;
}

static Bool filtered(PicturePtr p)
{
    return p && !filter_exact(p->filter);
}

/* A filter that reads more than a pixel's own texel is fb's, and EXA must not see it: without
 * looking at the filter it copies such a source, tiles with it or fills with its one texel.
 * FALSE, nothing drawn, for any other request. */
static Bool filtered_request(CARD8 op, PicturePtr src, PicturePtr mask, PicturePtr dst, INT16 sx,
                             INT16 sy, INT16 mx, INT16 my, INT16 dx, INT16 dy, CARD16 width,
                             CARD16 height)
{
    struct shape_access access;
    if (!(filtered(src) || filtered(mask)) || !shape_begin(&access, op, NULL, src, dst))
        return FALSE;
    shape_expose(&access, mask, FALSE);
    shape_expose(&access, mask ? mask->alphaMap : NULL, FALSE);
    fbComposite(op, src, mask, dst, sx, sy, mx, my, dx, dy, width, height);
    shape_end(&access, dst);
    return TRUE;
}

/* Whether the rectangle has its pixels in the picture's pixmap. A window may stick out of it: over
 * the screen's edge, or a child over its redirected parent's. */
static Bool in_pixmap(PicturePtr p, int x, int y, int width, int height)
{
    const DrawablePtr d = p->pDrawable;
    if (d->type != DRAWABLE_WINDOW)
        return TRUE;
    const PixmapPtr pixmap = d->pScreen->GetWindowPixmap((WindowPtr)d);
    x += drawable_offset(p, pixmap, FALSE);
    y += drawable_offset(p, pixmap, TRUE);
    return x >= 0 && y >= 0 && x + width <= pixmap->drawable.width &&
           y + height <= pixmap->drawable.height;
}

/* EXA makes a copy or a tile of a composite without looking at all of the request. The rectangle
 * inside a drawable whose clip limits nothing is a copy, and the one request that may cross depths.
 * EXA copies a window's rectangle from outside its pixmap too, where fb reads transparent texels.
 * A tile would land a window's position off: EXA's Composite passes the pattern's origin on
 * the screen and its tiled fill takes the window's position from it once more. */
static enum poulsback_copies composite_copies(PicturePtr src, PicturePtr dst, int sx, int sy,
                                              int width, int height)
{
    const DrawablePtr s = src->pDrawable, d = dst->pDrawable;
    if (!s)
        return POULSBACK_COPIES_EQUAL;
    if (sx >= 0 && sy >= 0 && sx + width <= s->width && sy + height <= s->height) {
        if (!in_pixmap(src, sx, sy, width, height))
            return POULSBACK_COPIES_NONE;
        return !src->clientClip ? POULSBACK_COPIES_NARROWER : POULSBACK_COPIES_EQUAL;
    }
    return (d->x || d->y) && src->repeat && src->repeatType == RepeatNormal
               ? POULSBACK_COPIES_NONE
               : POULSBACK_COPIES_EQUAL;
}

/* Above EXA's Composite, which learns the rectangles only after the target's CPU access: a request
 * that writes the whole target needs no postponed fill drawn under it, and an opaque picture over
 * all of it is a copy of rows. */
static void CompositeRequest(CARD8 op, PicturePtr src, PicturePtr mask, PicturePtr dst, INT16 sx,
                             INT16 sy, INT16 mx, INT16 my, INT16 dx, INT16 dy, CARD16 width,
                             CARD16 height)
{
    if (filtered_request(op, src, mask, dst, sx, sy, mx, my, dx, dy, width, height))
        return;
    if ((op == PictOpSrc || op == PictOpOver) &&
        whole_target(src, mask, dst, dx, dy, width, height)) {
        int top;
        const Bool opaque = opaque_texels(src, dst, sx - dx, sy - dy, &top);
        /* pixman draws such a source onto xRGB as it is and onto ARGB with every alpha byte 0xff,
         * for Src and Over alike. */
        if (opaque && (dst->format == PICT_x8r8g8b8 || dst->format == PICT_a8r8g8b8) &&
            poulsback_exa_copy_whole((PixmapPtr)src->pDrawable, (PixmapPtr)dst->pDrawable, sx - dx,
                                     top, src->transform != NULL, dst->format == PICT_a8r8g8b8))
            return;
        if (opaque)
            poulsback_exa_drop_fill((PixmapPtr)dst->pDrawable);
    }
    if ((op == PictOpSrc || op == PictOpOver) && opaque_picture(src, mask, dst)) {
        BoxRec box = {dx, dy, dx + width, dy + height};
        RegionRec region;
        RegionInit(&region, &box, 1);
        RegionIntersect(&region, &region, dst->pCompositeClip);
        const Bool done = poulsback_exa_copy_region(
            (PixmapPtr)src->pDrawable, (PixmapPtr)dst->pDrawable, &region, dx - sx, dy - sy);
        RegionUninit(&region);
        if (done)
            return;
    }
    struct poulsback *pb = pb_of(xf86ScreenToScrn(dst->pDrawable->pScreen));
    pb->copies = composite_copies(src, dst, sx, sy, width, height);
    pb->render->composite(op, src, mask, dst, sx, sy, mx, my, dx, dy, width, height);
    pb->copies = POULSBACK_COPIES_EQUAL;
}

void poulsback_render_capture_fb(struct poulsback *pb, ScreenPtr screen)
{
    PictureScreenPtr ps = GetPictureScreenIfSet(screen);
    if (!ps)
        return;
    pb->fb_trapezoids = (void (*)(void))ps->Trapezoids;
    pb->fb_triangles = (void (*)(void))ps->Triangles;
}

void poulsback_render_screen_init(struct poulsback *pb, ScreenPtr screen)
{
    PictureScreenPtr ps = GetPictureScreenIfSet(screen);
    struct poulsback_render *r = pb->render;
    if (!ps || !r)
        return;
    r->trapezoids = ps->Trapezoids;
    r->triangles = ps->Triangles;
    r->composite = ps->Composite;
    r->fb_trapezoids = (TrapezoidsProcPtr)pb->fb_trapezoids;
    r->fb_triangles = (TrianglesProcPtr)pb->fb_triangles;
    ps->Trapezoids = Trapezoids;
    ps->Triangles = Triangles;
    ps->Composite = CompositeRequest;
}

Bool poulsback_render_init(struct poulsback *pb, ExaDriverPtr exa)
{
    /* A record an earlier generation kept with its held engine stays. */
    struct poulsback_render *r = pb->render;
    if (!r) {
        r = calloc(1, sizeof(*r));
        if (!r)
            return FALSE;
        r->core = pb->core;
        if (sgx535_vertex_passthrough(r->core, 8, &r->vertex_code) != SGX535_VERTEX_OK) {
            free(r);
            return FALSE;
        }
        r->vertex = (struct poulsback_frame_gpu_program){.id = (uintptr_t)r,
                                                         .words = r->vertex_code.words,
                                                         .instruction_count =
                                                             r->vertex_code.instruction_count,
                                                         .temps = r->vertex_code.temps,
                                                         .core = r->core};
        r->rect = r->rects;
        pb->render = r;
    }
    exa->CheckComposite = CheckComposite;
    exa->PrepareComposite = PrepareComposite;
    exa->Composite = Composite;
    exa->DoneComposite = DoneComposite;
    return TRUE;
}

void poulsback_render_close(struct poulsback *pb)
{
    struct poulsback_render *r = pb->render;
    if (!r)
        return;
    const unsigned builds = r->engine ? poulsback_engine_state_builds(r->engine) : 0;
    int status = r->held ? 0 : 1;
    int error = r->engine && !r->held ? poulsback_engine_destroy(r->engine, &status) : 0;
    xf86Msg(X_INFO,
            "%s: Render: %lu prepared, %lu submitted, %lu completed, "
            "%lu GPU quads (%lu Src, %lu Over, %lu A8 masked), "
            "%lu known-unpublished fb quads; held %d\n",
            POULSBACK_NAME, r->prepared, r->submitted, r->completed, r->quads,
            r->op_quads[SGX535_RENDER_SRC], r->op_quads[SGX535_RENDER_OVER], r->masked, r->refused,
            r->held || error || status != 1);
    xf86Msg(X_INFO,
            "%s: Render route: %lu requests declined, %lu quads on fb by the size gate (%lu jobs "
            "onto a promoted root buffer; on the GPU %lu for an operand, %lu over the cap, largest "
            "%llu px)\n",
            POULSBACK_NAME, r->declined, r->gated, r->promoted_fb, r->promoted_gpu[0],
            r->promoted_gpu[1], (unsigned long long)r->promoted_gpu_px_max);
    xf86Msg(X_INFO,
            "%s: Render shapes: %lu requests on fb; %lu declined Overs not split; %lu trapezoid "
            "requests drawn in parts, %lu of them with a box without a mask (%lu boxes and %lu "
            "clears filled)\n",
            POULSBACK_NAME, r->shapes, r->single_over, r->split_traps, r->split_boxes,
            r->fill_boxes, r->fill_clears);
    xf86Msg(X_INFO,
            "%s: Render coverage: %lu GPU quads inside their operands without the test; "
            "%lu runs kept it (twin refused)\n",
            POULSBACK_NAME, r->inside_quads, r->inside_kept);
    xf86Msg(X_INFO, "%s: Render on the 2D core: %lu Overs, %lu turned copies\n", POULSBACK_NAME,
            r->twod_quads[1], r->twod_quads[0]);
    if (r->outside)
        xf86Msg(X_INFO,
                "%s: Render sources: %lu draws from a buffer outside the texture unit's reach\n",
                POULSBACK_NAME, r->outside);
    xf86Msg(
        X_INFO,
        "%s: Render runs: %lu more runs where a flush changed its inside reads; %lu jobs without "
        "a draw; %u frame states built\n",
        POULSBACK_NAME, r->runs, r->copy_jobs, builds);
    xf86Msg(X_INFO, "%s: Render stage: %lu tiles of targets over 2048, %lu GPU quads\n",
            POULSBACK_NAME, r->staged_tiles, r->staged_quads);
    /* EXA's privates are gone, so the stage's pixmap cannot be destroyed; its BO goes here. */
    if (r->stage_priv)
        poulsback_pixmap_release_bo(pb, r->stage_priv);
    r->stage = NULL;
    r->stage_priv = NULL;
    if (r->held || error || status != 1) {
        /* After an unknown publication the engine stays held, for every later generation too. */
        r->held = TRUE;
        pb->lost = TRUE;
        pb->accel = FALSE;
        return;
    }
    while (r->programs) {
        struct render_program *p = r->programs;
        r->programs = p->next;
        free(p);
    }
    free(r);
    pb->render = NULL;
}

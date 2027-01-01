// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* vaPutSurface's and Bob's 3D draws, on the X-free video draw that the DDX uses too
 * (src/raster/poulsback_video_draw.c). Ordering is implicit: a job names the BO it reads and the BO
 * it writes, so it waits for the decode, and the X server's copy or flip waits for it. The CPU
 * waits only for capacity and on error paths. */

#include "poulsback_va.h"
#include "va_bob.h"

#include "poulsback_engine.h"
#include "poulsback_fence.h"
#include "poulsback_video_draw.h"
#include "sgx535_vertex.h"
#include "sgx_frame_core.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

struct program {
    bool ready;
    struct sgx535_fs_variant variant;
};

struct pb_va_draw_state {
    struct poulsback_engine *engine;
    struct sgx535_vertex_code vertex_code;
    struct poulsback_frame_gpu_program vertex;
    struct program program[2]; /* by matrix: BT.601, BT.709 */
    struct program bob[2];     /* VA bob's passes: luma, chroma */
    /* Their completions, kept for pb_va_draw_bob_check. */
    struct pipe_fence_handle *bob_done[2];
    uint32_t constants[SGX535_FS_MAX_CONSTANTS];
    struct poulsback_frame_fragment fragment;
    uint32_t generation;
    bool held; /* the GPU was lost under a job: no more 3D work */
};

static const struct sgx535_fs_variant *program(struct pb_va_draw_state *st, bool bt709)
{
    struct program *p = &st->program[bt709];
    const struct sgx535_render_key key = {.op = SGX535_RENDER_SRC,
                                          .source = SGX535_RENDER_YUV_NV12,
                                          .source_repeat = SGX535_RENDER_PAD,
                                          .target_opaque = 1,
                                          .matrix =
                                              bt709 ? SGX535_RENDER_BT709 : SGX535_RENDER_BT601};
    if (!p->ready)
        p->ready = poulsback_video_program(poulsback_engine_core(st->engine), &key, &pb_va_epilogue,
                                           &p->variant);
    return p->ready ? &p->variant : NULL;
}

static const struct sgx_frame_core *frame_core(const struct pb_va_draw_state *st)
{
    return sgx_frame_core_of(poulsback_engine_core(st->engine));
}

/* The texture words of a plane view: Y as U8 or UV as U8U8, clamped to its edge. */
static bool view_words(const struct sgx_frame_core *core, bool chroma, uint32_t width,
                       uint32_t height, uint32_t pitch, uint64_t base, bool linear,
                       struct sgx_texture_words *words)
{
    struct sgx535_texture_layout layout;
    const uint8_t filter = linear ? SGX535_FILTER_LINEAR : SGX535_FILTER_NEAREST;
    const struct sgx535_texture_sampler sampler = {
        .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE},
        .min_filter = filter,
        .mag_filter = filter};
    const struct sgx535_texture_view view = {0};
    return base <= UINT32_MAX &&
           core->texture_rows(&layout, chroma ? SGX535_TEXEL_U8U8 : SGX535_TEXEL_U8, width, height,
                              pitch) == SGX535_TEXTURE_OK &&
           core->texture_words(&layout, &sampler, &view, (uint32_t)base, words) ==
               SGX535_TEXTURE_OK;
}

static bool plane_words(const struct pb_va_draw_state *st, const struct pb_va_draw *d, bool chroma,
                        struct sgx_texture_words *words)
{
    return view_words(frame_core(st), chroma, chroma ? (d->src_width + 1u) / 2u : d->src_width,
                      chroma ? (d->src_height + 1u) / 2u : d->src_height, d->src_stride,
                      (uint64_t)d->src_gpu_va + (chroma ? d->chroma_offset : 0u), d->linear, words);
}

/* TC0 is normalized to the luma plane: both planes are read at it. */
static void quad(void *user, uint32_t i, float out[6][POULSBACK_VIDEO_DRAW_FLOATS])
{
    static const unsigned corner[6][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 0}, {1, 1}, {0, 1}};
    const struct pb_va_draw *d = user;
    const struct pb_va_rect *c = &d->clip[i];
    const double sx = (double)d->src.width / d->dst.width;
    const double sy = (double)d->src.height / d->dst.height;
    for (unsigned v = 0; v < 6; v++) {
        const double x = c->x + (double)(corner[v][0] * c->width);
        const double y = c->y + (double)(corner[v][1] * c->height);
        out[v][0] = (float)(2.0 * x / d->dst_width - 1.0);
        out[v][1] = (float)(1.0 - 2.0 * y / d->dst_height);
        out[v][2] = 0;
        out[v][3] = 1;
        out[v][4] = (float)((d->src.x + (x - d->dst.x) * sx) / d->src_width);
        out[v][5] = (float)((d->src.y + (y - d->dst.y) * sy) / d->src_height);
        out[v][6] = out[v][7] = 0;
    }
}

/* covered: the quads write the whole target, so the job does not load its old colours. */
struct quads {
    uint32_t width, height, count;
    poulsback_video_vertices_fn vertices;
    void *user;
    bool covered;
    struct pipe_fence_handle **keep; /* the completion, or NULL to drop it */
};

static int draw_job(struct pb_va_draw_state *st, const struct quads *q,
                    const struct poulsback_engine_buffer *target,
                    enum poulsback_publication *publication)
{
    struct poulsback_frame_shape s;
    struct poulsback_frame_gpu_draw draw;
    poulsback_video_draw_init(&st->vertex, &st->fragment, &draw);
    poulsback_video_shape(q->width, q->height, &s);
    int error = poulsback_video_prepare(st->engine, &s, &draw, q->count);
    if (!error)
        error = (q->covered ? poulsback_video_draws_covered : poulsback_video_draws)(
            st->engine, &s, &draw, q->count, q->vertices, q->user);
    struct pipe_fence_handle *completion = NULL;
    if (!error)
        error = poulsback_engine_submit(st->engine, target, NULL, &completion, publication);
    if (!error && q->keep)
        poulsback_fence_reference(q->keep, completion);
    poulsback_fence_reference(&completion, NULL);
    return error;
}

static int job(struct pb_va_draw_state *st, const void *arg,
               enum poulsback_publication *publication)
{
    const struct pb_va_draw *d = arg;
    const struct quads q = {d->dst_width, d->dst_height, d->clip_count, quad,
                            (void *)d,    d->covered,    NULL};
    const struct poulsback_engine_buffer target = {.handle = d->dst_handle,
                                                   .stride = d->dst_pitch,
                                                   .gpu_va = d->dst_gpu_va,
                                                   .size = d->dst_size};
    return draw_job(st, &q, &target, publication);
}

/* Runs JOB. No capacity (nothing armed): waits for the GPU and submits once more. Another error
 * known to be before the publication drops the frame. After the rest, and any EIO or ENODEV, the
 * GPU may be lost or still run the job: the engine is held and never used again. */
typedef int (*job_fn)(struct pb_va_draw_state *, const void *, enum poulsback_publication *);

static int run(struct pb_va_draw_state *st, job_fn fn, const void *arg)
{
    for (bool retried = false;;) {
        enum poulsback_publication publication = POULSBACK_PUBLICATION_NOT;
        int error = fn(st, arg, &publication);
        const bool known = publication == POULSBACK_PUBLICATION_NOT;
        if (error && known && (error == -ENOMEM || error == -ENOSPC) && !retried) {
            retried = true;
            poulsback_engine_abort(st->engine);
            error = poulsback_engine_idle(st->engine);
            if (!error)
                continue;
        }
        if (error) {
            if (known && error != -EIO && error != -ENODEV)
                poulsback_engine_abort(st->engine);
            else
                st->held = true;
        }
        return error;
    }
}

static int state_ready(int drm_fd, void **state)
{
    struct pb_va_draw_state *st = *state;
    if (!st && !(*state = st = calloc(1, sizeof(*st))))
        return -ENOMEM;
    if (st->held)
        return -EIO;
    /* It refuses a core that the driver does not know. */
    const int ret = st->engine ? 0 : poulsback_engine_create(drm_fd, &st->engine);
    if (ret)
        return ret;
    if (st->vertex.id)
        return 0;
    const enum sgx_use_core core = poulsback_engine_core(st->engine);
    if (sgx535_vertex_passthrough(core, POULSBACK_VIDEO_DRAW_FLOATS, &st->vertex_code) !=
        SGX535_VERTEX_OK)
        return -EINVAL;
    st->vertex =
        (struct poulsback_frame_gpu_program){.id = (uintptr_t)st,
                                             .words = st->vertex_code.words,
                                             .instruction_count = st->vertex_code.instruction_count,
                                             .temps = st->vertex_code.temps,
                                             .core = core};
    return 0;
}

static int fragment_run(struct pb_va_draw_state *st, const struct sgx535_fs_variant *v,
                        const struct sgx_texture_words texture[2], const uint32_t *handle,
                        job_fn fn, const void *arg)
{
    const struct poulsback_video_sources src = {
        .words = texture, .samplers = 2, .bos = handle, .bo_count = 1};
    if (!poulsback_video_fragment(v, (uintptr_t)v, ++st->generation, &src, st->constants,
                                  &st->fragment))
        return -EINVAL;
    return run(st, fn, arg);
}

int pb_va_draw_nv12(void *user, int drm_fd, void **state, const struct pb_va_draw *d)
{
    struct pb_va_draw_state *st = *state;
    struct sgx_texture_words texture[2];
    (void)user;
    if (!d->clip_count || d->clip_count > POULSBACK_FRAME_WINDOW_DRAWS)
        return -EINVAL;
    const int ready = state_ready(drm_fd, state);
    if (ready)
        return ready;
    st = *state;
    const struct sgx535_fs_variant *v = program(st, d->bt709);
    if (!v || !plane_words(st, d, false, &texture[0]) || !plane_words(st, d, true, &texture[1]))
        return -EINVAL;
    return fragment_run(st, v, texture, &d->src_handle, job, d);
}

struct bob_pass {
    const struct pb_va_bob_draw *d;
    struct pb_va_bob_plane plane;
    bool chroma;
};

static void bob_quad(void *user, uint32_t i, float out[6][POULSBACK_VIDEO_DRAW_FLOATS])
{
    const struct bob_pass *p = user;
    pb_va_bob_vertices(&p->plane, i, out);
}

static const struct sgx535_fs_variant *bob_program(struct pb_va_draw_state *st, bool chroma)
{
    struct program *p = &st->bob[chroma];
    if (!p->ready) {
        struct sgx535_render_ir ir;
        p->ready = pb_va_bob_ir(chroma, &ir) == SGX535_FS_OK &&
                   poulsback_video_program_ir(poulsback_engine_core(st->engine), &ir,
                                              &pb_va_epilogue, &p->variant);
    }
    return p->ready ? &p->variant : NULL;
}

/* The field view: every second row at twice the pitch. */
static bool bob_words(const struct pb_va_draw_state *st, const struct bob_pass *p,
                      struct sgx_texture_words *words)
{
    return view_words(frame_core(st), p->chroma, p->plane.view_width, p->plane.view_height,
                      p->plane.view_pitch, (uint64_t)p->d->src_gpu_va + p->plane.view_offset, false,
                      words);
}

static int bob_job(struct pb_va_draw_state *st, const void *arg,
                   enum poulsback_publication *publication)
{
    const struct bob_pass *p = arg;
    const struct quads q = {p->plane.target_width,
                            p->plane.target_height,
                            p->plane.quad_count,
                            bob_quad,
                            (void *)p,
                            true,
                            &st->bob_done[p->chroma]};
    const struct poulsback_engine_buffer target = {
        .handle = p->d->dst_handle,
        .stride = p->plane.target_stride,
        .gpu_va = (uint64_t)p->d->dst_gpu_va + p->plane.target_offset,
        .size = p->d->dst_size - p->plane.target_offset,
        .format = p->chroma ? POULSBACK_FRAME_TARGET_R8G8 : POULSBACK_FRAME_TARGET_R8};
    return draw_job(st, &q, &target, publication);
}

static void bob_drop(struct pb_va_draw_state *st)
{
    for (unsigned i = 0; i < 2; i++)
        poulsback_fence_reference(&st->bob_done[i], NULL);
}

int pb_va_draw_bob(void *user, int drm_fd, void **state, const struct pb_va_bob_draw *d)
{
    struct bob_pass p[2];
    const struct sgx535_fs_variant *v[2];
    struct sgx_texture_words texture[2][2];
    (void)user;
    if (d->src_handle == d->dst_handle)
        return -EINVAL;
    const int ready = state_ready(drm_fd, state);
    if (ready)
        return ready;
    struct pb_va_draw_state *st = *state;
    bob_drop(st);
    /* Both passes are checked before the first is submitted. */
    for (unsigned c = 0; c < 2; c++) {
        p[c] = (struct bob_pass){.d = d, .chroma = c != 0};
        v[c] = bob_program(st, p[c].chroma);
        if (!v[c] || !pb_va_bob_plane(&d->job, p[c].chroma, &p[c].plane) ||
            p[c].plane.target_offset >= d->dst_size || !bob_words(st, &p[c], &texture[c][0]))
            return -EINVAL;
        texture[c][1] = texture[c][0];
    }
    for (unsigned c = 0; c < 2; c++) {
        const int error = fragment_run(st, v[c], texture[c], &d->src_handle, bob_job, &p[c]);
        if (error) {
            /* Nothing of a failed call stays in flight: the luma pass is waited for. */
            if (c && !st->held)
                (void)poulsback_engine_idle(st->engine);
            return error;
        }
    }
    return 0;
}

int pb_va_draw_bob_check(void *user, void *state, bool wait)
{
    struct pb_va_draw_state *st = state;
    int error = 0;
    (void)user;
    if (!st)
        return 0;
    /* Error path (the output's fence import failed): waits under the caller's locks, bounded by the
     * kernel's job timeout. The wait stops at the first failing slot, so after a failure the passes
     * may still run: the engine is held and the caller keeps every writer off the output. */
    if (wait && (st->held || poulsback_engine_idle(st->engine))) {
        st->held = true;
        bob_drop(st);
        return 1;
    }
    for (unsigned i = 0; i < 2; i++) {
        int status = 0;
        if (st->bob_done[i] && !error &&
            (poulsback_fence_completion(st->bob_done[i], &status) || status < 0))
            error = status < 0 ? status : -EIO;
    }
    bob_drop(st);
    return error;
}

void pb_va_draw_release(void *user, void *state)
{
    struct pb_va_draw_state *st = state;
    (void)user;
    if (!st)
        return;
    bob_drop(st);
    if (st->engine && !st->held) {
        int status = 1;
        (void)poulsback_engine_destroy(st->engine, &status);
    }
    free(st);
}

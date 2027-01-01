// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#define _POSIX_C_SOURCE 200809L

#include "../../include/poulsback/poulsback_pbs1.h"
#include "msvdx_regs.h"
#include "msvdx_validate.h"
#include "msvdx_vlc_vc1.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_va.h"
#include "poulsback_video_uapi.h"
#include <va/va_backend_vpp.h>
#include <va/va_vpp.h>
#include <assert.h>
#include <drm.h>
#include <drm_fourcc.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

/* VIDEO_INFO's stride_mask on GMA 500. */
#define POULSBO_STRIDES                                                                            \
    (POULSBACK_VIDEO_STRIDE_512 | POULSBACK_VIDEO_STRIDE_1024 | POULSBACK_VIDEO_STRIDE_2048 |      \
     POULSBACK_VIDEO_STRIDE_4096)

static _Atomic unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        assert(x);                                                                                 \
        ++checks;                                                                                  \
    } while (0)

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

struct mock_bo_rec {
    uint32_t handle;
    uint32_t gpu_va;
    uint32_t size;
    void *cpu;
    uint32_t view_of; /* a 2D view's parent */
};

struct mock_hw {
    /* A second client thread's whole vaSyncSurface, run inside the next timed wait on syncobj. */
    struct {
        uint32_t syncobj;
        VADriverContextP ctx;
        VASurfaceID surface;
        VAStatus (*sync)(VADriverContextP, VASurfaceID);
        VAStatus status;
    } sync_during_wait;
    pthread_mutex_t mu;
    uint32_t fail_submit_at; /* submit_count value whose submit fails (0: none) */
    struct pb_va_info info;
    uint32_t probe_calls;
    uint32_t next_handle;
    uint32_t next_va;
    uint32_t live_bos;
    uint32_t live_syncobjs;
    uint32_t next_syncobj;
    bool fail_alloc;
    uint32_t syncobj_creates, fail_syncobj_at; /* the create (1-based) that fails, 0: none */
    /* A clock for ops.clock_ns (hw_clock): a timed wait moves it by wait_cost_ns; the last
     * timed wait's limit. */
    uint64_t now_ns, wait_cost_ns, last_wait_ns;
    int wait_rc;
    uint32_t wait_calls;
    int bo_wait_rc;
    pthread_mutex_t *bo_wait_lock;
    uint32_t last_bo_wait_count;
    struct pb_va_submit_bo last_bo_wait[4];
    int export_fd;
    uint32_t export_calls;
    uint32_t last_export_handle;
    struct mock_bo_rec recs[256];
    uint32_t submit_count;
    struct pb_va_submit last_submit;
    struct pb_va_submit_bo last_bos[PB_VA_SUBMIT_MAX_BOS];
    uint8_t last_cmdbuf[PB_VA_CMDBUF_MAX_BYTES];
    uint32_t last_cmd_va;
    uint32_t last_cmd_size;
    /* By submission (index submit_count - 1, mod 8): message count, the first message's flags
     * and first_mb, the last message's flags. */
    uint32_t log_msgs[8];
    uint32_t log_first_flags[8];
    uint16_t log_first_mb[8];
    uint32_t log_last_flags[8];
    /* Fences by syncobj handle (< 64): a submission replaces its out_syncobj's (the kernel's
     * replace_fence), with -EIO when it is submission fail_fence_at (1-based); a transfer copies
     * one (transfer_rc: its failure). A wait returns wait_rc when set, else the fence's error. */
    int fence_err[64];
    uint32_t fail_fence_at;
    uint32_t pending_once; /* a syncobj whose next zero-timeout wait reads as not signalled */
    int transfer_rc;
    uint32_t transfers;
    /* The 2D transport (opt-in, mock_enable_2d): views over a BO's pages, copies done at once. */
    uint32_t views_live, copies_2d, bo_waits;
    struct pb_va_copy_2d last_copy;
};

static bool mock_probe(void *user, int drm_fd, struct pb_va_info *out)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    (void)drm_fd;
    ++hw->probe_calls;
    *out = hw->info;
    out->max_msgs = POULSBACK_VIDEO_SUBMIT_MAX_MSGS_LARGE;
    out->max_cmd_bytes = POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES_LARGE;
    return true;
}

static bool mock_bo_alloc(void *user, int drm_fd, uint32_t size, bool wc, struct pb_va_bo *out)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    void *mem;
    uint32_t aligned = (size + 4095u) & ~4095u;
    (void)drm_fd;
    (void)wc;
    if (hw->fail_alloc)
        return false;
    /* Page-aligned whole pages, as the kernel maps a BO (the WC reader's aligned loads rely on it). */
    mem = aligned_alloc(4096u, aligned);
    if (!mem)
        return false;
    memset(mem, 0, aligned);
    out->handle = ++hw->next_handle;
    out->gpu_va = hw->next_va;
    out->size = size;
    out->cpu = mem;
    hw->next_va += aligned;
    ++hw->live_bos;
    {
        unsigned i;
        for (i = 0; i < 256u; ++i) {
            if (!hw->recs[i].handle) {
                hw->recs[i].handle = out->handle;
                hw->recs[i].gpu_va = out->gpu_va;
                hw->recs[i].size = out->size;
                hw->recs[i].cpu = out->cpu;
                break;
            }
        }
    }
    return true;
}

static void mock_bo_free(void *user, int drm_fd, struct pb_va_bo *bo)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    unsigned i;
    (void)drm_fd;
    CHECK(hw->live_bos > 0u);
    for (i = 0; i < 256u; ++i) {
        if (hw->recs[i].handle == bo->handle) {
            memset(&hw->recs[i], 0, sizeof(hw->recs[i]));
            break;
        }
    }
    --hw->live_bos;
    if (!bo->cpu && hw->views_live) /* a view: the pages are its parent's */
        --hw->views_live;
    free(bo->cpu);
    memset(bo, 0, sizeof(*bo));
}

static int mock_export_dmabuf(void *user, int drm_fd, uint32_t handle)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    (void)drm_fd;
    CHECK(handle > 0u);
    ++hw->export_calls;
    hw->last_export_handle = handle;
    return hw->export_fd;
}

static bool mock_syncobj_create(void *user, int drm_fd, uint32_t *out)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    (void)drm_fd;
    if (++hw->syncobj_creates == hw->fail_syncobj_at)
        return false;
    *out = ++hw->next_syncobj;
    ++hw->live_syncobjs;
    return true;
}

static void mock_syncobj_destroy(void *user, int drm_fd, uint32_t handle)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    (void)drm_fd;
    CHECK(handle > 0u && hw->live_syncobjs > 0u);
    --hw->live_syncobjs;
}

static int mock_syncobj_wait(void *user, int drm_fd, uint32_t handle, uint64_t timeout_ns)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    int rc;
    (void)drm_fd;
    assert(handle > 0u);
    pthread_mutex_lock(&hw->mu);
    ++hw->wait_calls;
    rc = hw->wait_rc ? hw->wait_rc : handle < 64u ? hw->fence_err[handle] : 0;
    if (timeout_ns) {
        hw->last_wait_ns = timeout_ns;
        hw->now_ns += hw->wait_cost_ns;
    }
    if (handle == hw->pending_once && !timeout_ns) {
        hw->pending_once = 0u;
        rc = 1;
    }
    pthread_mutex_unlock(&hw->mu);
    if (handle == hw->sync_during_wait.syncobj && timeout_ns) {
        hw->sync_during_wait.syncobj = 0u;
        hw->sync_during_wait.status =
            hw->sync_during_wait.sync(hw->sync_during_wait.ctx, hw->sync_during_wait.surface);
    }
    return rc;
}

/* For sync_during_wait: the surface gets its next picture, a good one, before the first waiter
 * returns, with the failed one settled by this sync, with both settled, or with neither. */
static VAStatus next_unsynced(VADriverContextP ctx, VASurfaceID surface)
{
    struct pb_va_surface *s = pb_va_lookup_surface(ctx->pDriverData, surface);
    CHECK(s);
    ++s->submit_seq;
    s->submitted = true;
    s->last_failed = s->picture_incomplete = false;
    s->part_count = 0u;
    return VA_STATUS_ERROR_DECODING_ERROR;
}
static VAStatus destroy_during_wait(VADriverContextP ctx, VASurfaceID surface)
{
    return ctx->vtable->vaDestroySurfaces(ctx, &surface, 1);
}
static VAStatus sync_then_next(VADriverContextP ctx, VASurfaceID surface)
{
    const VAStatus status = ctx->vtable->vaSyncSurface(ctx, surface);
    (void)next_unsynced(ctx, surface);
    return status;
}
static VAStatus sync_then_next_synced(VADriverContextP ctx, VASurfaceID surface)
{
    const VAStatus status = sync_then_next(ctx, surface);
    CHECK(ctx->vtable->vaSyncSurface(ctx, surface) == VA_STATUS_SUCCESS);
    return status;
}

/* The 3D draw (va_draw.c, over the Mesa archive) is not in this suite: the DRM ops' draw entries
 * reach these, which no case here calls (the draw cases set their own mocks). */
int pb_va_draw_nv12(void *user, int drm_fd, void **state, const struct pb_va_draw *draw)
{
    (void)user, (void)drm_fd, (void)state, (void)draw;
    CHECK(!"pb_va_draw_nv12 reached");
    return -EOPNOTSUPP;
}
int pb_va_draw_bob(void *user, int drm_fd, void **state, const struct pb_va_bob_draw *bob)
{
    (void)user, (void)drm_fd, (void)state, (void)bob;
    CHECK(!"pb_va_draw_bob reached");
    return -EOPNOTSUPP;
}
int pb_va_draw_bob_check(void *user, void *state, bool wait)
{
    (void)user, (void)state, (void)wait;
    CHECK(!"pb_va_draw_bob_check reached");
    return -EOPNOTSUPP;
}
void pb_va_draw_release(void *user, void *state)
{
    (void)user, (void)state;
}

static uint64_t hw_clock(void *user)
{
    return ((struct mock_hw *)user)->now_ns;
}

static int mock_syncobj_transfer(void *user, int drm_fd, uint32_t dst, uint32_t src)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    (void)drm_fd;
    CHECK(dst > 0u && dst < 64u && src > 0u && src < 64u && dst != src);
    ++hw->transfers;
    if (hw->transfer_rc)
        return hw->transfer_rc;
    hw->fence_err[dst] = hw->fence_err[src];
    return 0;
}

static int mock_bo_wait(void *user, int drm_fd, const struct pb_va_submit_bo *bos, uint32_t count,
                        uint32_t timeout_ms)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    (void)drm_fd;
    CHECK(count >= 1u && count <= 4u && timeout_ms == 2000u);
    ++hw->bo_waits;
    CHECK(!hw->bo_wait_lock || pthread_mutex_trylock(hw->bo_wait_lock) == EBUSY);
    hw->last_bo_wait_count = count;
    memcpy(hw->last_bo_wait, bos, count * sizeof(bos[0]));
    return hw->bo_wait_rc;
}

static struct mock_bo_rec *mock_rec(struct mock_hw *hw, uint32_t handle)
{
    for (unsigned i = 0; i < 256u; ++i)
        if (hw->recs[i].handle == handle)
            return &hw->recs[i];
    return NULL;
}

/* A view: a record of its own handle over the parent's pages; no CPU map of its own. */
static int mock_bo_view_2d(void *user, int drm_fd, uint32_t parent, uint32_t size,
                           struct pb_va_bo *out)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    const struct mock_bo_rec *p = mock_rec(hw, parent);
    struct mock_bo_rec *r = mock_rec(hw, 0u);
    (void)drm_fd;
    CHECK(p && r && p->size == size);
    for (unsigned i = 0; i < 256u; ++i) /* one view per parent, as the kernel's */
        if (hw->recs[i].handle && hw->recs[i].view_of == parent)
            return -EBUSY;
    *r = (struct mock_bo_rec){++hw->next_handle, hw->next_va, size, p->cpu, parent};
    hw->next_va += (size + 4095u) & ~4095u;
    *out = (struct pb_va_bo){.handle = r->handle, .gpu_va = r->gpu_va, .size = size};
    ++hw->live_bos;
    ++hw->views_live;
    return 0;
}

static uint32_t mock_context_2d_create(void *user, int drm_fd)
{
    (void)user, (void)drm_fd;
    return 5u;
}

static void mock_context_2d_destroy(void *user, int drm_fd, uint32_t context)
{
    (void)user, (void)drm_fd;
    CHECK(context == 5u);
}

static int mock_copy_2d(void *user, int drm_fd, uint32_t context, uint32_t out_syncobj,
                        const struct pb_va_copy_2d *c)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    const struct mock_bo_rec *src = mock_rec(hw, c->src), *dst = mock_rec(hw, c->dst);
    (void)drm_fd;
    CHECK(context == 5u && out_syncobj > 0u && out_syncobj < 64u && src && dst);
    hw->last_copy = *c;
    ++hw->copies_2d;
    for (uint32_t row = c->y; row < c->y + c->height; ++row)
        memcpy((uint8_t *)dst->cpu + row * c->stride + c->x,
               (const uint8_t *)src->cpu + row * c->stride + c->x, c->width);
    for (uint32_t row = c->y / 2u; row < (c->y + c->height + 1u) / 2u; ++row)
        memcpy((uint8_t *)dst->cpu + c->chroma_offset + row * c->stride + c->x,
               (const uint8_t *)src->cpu + c->chroma_offset + row * c->stride + c->x, c->width);
    if (c->linear_dst) {
        const struct mock_bo_rec *ls = mock_rec(hw, c->linear_src),
                                 *ld = mock_rec(hw, c->linear_dst);
        CHECK(ls && ld && c->linear_rows * PB_VA_COPY_2D_LINEAR_STRIDE <= ld->size);
        memcpy(ld->cpu, ls->cpu, c->linear_rows * PB_VA_COPY_2D_LINEAR_STRIDE);
    }
    hw->fence_err[out_syncobj] = 0;
    return 0;
}

static void mock_enable_2d(struct pb_va_ops *ops)
{
    ops->bo_view_2d = mock_bo_view_2d;
    ops->context_2d_create = mock_context_2d_create;
    ops->context_2d_destroy = mock_context_2d_destroy;
    ops->copy_2d = mock_copy_2d;
}

static int mock_submit(void *user, int drm_fd, const struct pb_va_submit *req)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    struct msvdx_validate_bo vbos[PB_VA_SUBMIT_MAX_BOS];
    static uint8_t shadow[PB_VA_CMDBUF_MAX_BYTES];
    uint8_t msgs_out[PB_VA_CMDBUF_MSG_CAP * MSVDX_RENDER_BYTES];
    struct msvdx_validate_in vin;
    struct msvdx_validate_out vout;
    unsigned i, j;
    (void)drm_fd;
    CHECK(req->bo_count <= PB_VA_SUBMIT_MAX_BOS);
    pthread_mutex_lock(&hw->mu);
    if (hw->fail_submit_at && hw->submit_count + 1u == hw->fail_submit_at) {
        pthread_mutex_unlock(&hw->mu);
        return -EIO;
    }
    ++hw->submit_count;
    if (req->out_syncobj < 64u)
        hw->fence_err[req->out_syncobj] = hw->submit_count == hw->fail_fence_at ? -EIO : 0;
    hw->last_submit = *req;
    memcpy(hw->last_bos, req->bos, req->bo_count * sizeof(req->bos[0]));
    hw->last_submit.bos = hw->last_bos;
    hw->last_cmd_va = 0u;
    for (i = 0; i < 256u; ++i) {
        if (hw->recs[i].handle == req->cmd_bo_handle) {
            uint32_t sz = hw->recs[i].size;
            CHECK(sz >= PB_VA_CMDBUF_MIN_BYTES && sz <= PB_VA_CMDBUF_MAX_BYTES &&
                  (sz & 4095u) == 0u);
            memset(hw->last_cmdbuf, 0, sizeof(hw->last_cmdbuf));
            memcpy(hw->last_cmdbuf, hw->recs[i].cpu, sz);
            hw->last_cmd_va = hw->recs[i].gpu_va;
            hw->last_cmd_size = sz;
            break;
        }
    }
    CHECK(hw->last_cmd_va != 0u);
    for (i = 0; i < req->bo_count; ++i) {
        bool found = false;
        for (j = 0; j < 256u; ++j) {
            if (hw->recs[j].handle == req->bos[i].handle) {
                vbos[i].gpu_va = hw->recs[j].gpu_va;
                vbos[i].size = hw->recs[j].size;
                vbos[i].write = req->bos[i].write;
                found = true;
                break;
            }
        }
        CHECK(found);
    }
    vin = (struct msvdx_validate_in){
        hw->info.stride_mask, hw->last_cmdbuf, hw->last_cmd_va, hw->last_cmd_size,
        req->msg_offset,      req->msg_bytes,  req->msg_count,  vbos,
        req->bo_count,        0x4a280000u,     sizeof(shadow),  0x4a2a0000u,
    };
    vout = (struct msvdx_validate_out){shadow, 0u, msgs_out, 0u, false};
    CHECK(msvdx_validate_submit(&vin, &vout) == MSVDX_OK && vout.shadow_used > 0u);
    {
        struct msvdx_message first, last;
        const uint32_t slot = (hw->submit_count - 1u) % 8u;
        CHECK(msvdx_message_decode(hw->last_cmdbuf + req->msg_offset, MSVDX_RENDER_BYTES,
                                   MSVDX_HOST_TO_MTX, &first) == MSVDX_OK);
        CHECK(msvdx_message_decode(hw->last_cmdbuf + req->msg_offset +
                                       (req->msg_count - 1u) * MSVDX_RENDER_BYTES,
                                   MSVDX_RENDER_BYTES, MSVDX_HOST_TO_MTX, &last) == MSVDX_OK);
        hw->log_msgs[slot] = req->msg_count;
        hw->log_first_flags[slot] = first.payload.render.flags;
        hw->log_first_mb[slot] = first.payload.render.first_mb;
        hw->log_last_flags[slot] = last.payload.render.flags;
    }
    pthread_mutex_unlock(&hw->mu);
    return 0;
}

static struct pb_va_ops make_ops(struct mock_hw *hw)
{
    struct pb_va_ops ops = {
        .user = hw,
        .probe_info = mock_probe,
        .bo_alloc = mock_bo_alloc,
        .bo_free = mock_bo_free,
        .bo_export_dmabuf = mock_export_dmabuf,
        .syncobj_create = mock_syncobj_create,
        .syncobj_destroy = mock_syncobj_destroy,
        .syncobj_wait = mock_syncobj_wait,
        .syncobj_transfer = mock_syncobj_transfer,
        .bo_wait = mock_bo_wait,
        .submit = mock_submit,
    };
    pthread_mutex_init(&hw->mu, NULL);
    return ops;
}

static void test_stride_buckets(void)
{
    uint8_t mode = 0;
    CHECK(pb_va_pick_stride(320u, POULSBO_STRIDES, &mode) == 512u && mode == 4u);
    CHECK(pb_va_pick_stride(720u, POULSBO_STRIDES, &mode) == 1024u && mode == 5u);
    /* Poulsbo has no 1280 stride bucket: 720p uses 2048 (mode 6). */
    CHECK(pb_va_pick_stride(1280u, POULSBO_STRIDES, &mode) == 2048u && mode == 6u);
    CHECK(pb_va_pick_stride(1920u, POULSBO_STRIDES, &mode) == 2048u && mode == 6u);
    CHECK(pb_va_pick_stride(2049u, POULSBO_STRIDES, &mode) == 4096u && mode == 7u);
    CHECK(pb_va_pick_stride(4097u, POULSBO_STRIDES, &mode) == 0u);
    /* Lincroft offers the 1280 stride (mode 2), but MBAFF decodes wrongly at it (Q550,
     * h264-interlaced-720p): 720p takes 2048 there too, and widths up to 1024 keep 1024. */
    CHECK(pb_va_pick_stride(1280u, POULSBO_STRIDES | POULSBACK_VIDEO_STRIDE_1280, &mode) == 2048u &&
          mode == 6u);
    CHECK(pb_va_pick_stride(1024u, POULSBO_STRIDES | POULSBACK_VIDEO_STRIDE_1280, &mode) == 1024u &&
          mode == 5u);
}

static char g_va_error[256];

static void keep_va_error(VADriverContextP ctx, const char *message)
{
    (void)ctx;
    snprintf(g_va_error, sizeof(g_va_error), "%s", message);
}

static void test_fail_closed_init(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    memset(&hw, 0, sizeof(hw));
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    ctx.error_callback = keep_va_error;
    g_va_error[0] = '\0';
    hw.info.present = true;
    hw.info.fw_ready = false; /* firmware not ready */
    hw.info.stride_mask = POULSBO_STRIDES;
    ops = make_ops(&hw);
    CHECK(pb_va_init_with_ops(&ctx, 3, &ops) == VA_STATUS_ERROR_OPERATION_FAILED);
    CHECK(ctx.pDriverData == NULL);
    CHECK(!strcmp(g_va_error, "poulsback: MSVDX device or firmware unavailable\n"));
}

static void test_full_va_lifecycle_and_100_cycles(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    unsigned cycle;

    memset(&hw, 0, sizeof(hw));
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_MPEG2;
    hw.next_va = UINT32_C(0x60000000);
    hw.export_fd = 42;
    ops = make_ops(&hw);

    for (cycle = 0; cycle < 100u; ++cycle) {
        struct VADriverContext ctx;
        struct VADriverVTable vt;
        VAProfile profiles[10];
        VAEntrypoint eps[4];
        VAConfigAttrib cattr;
        VASurfaceAttrib sattrs[8];
        unsigned int num_sattrs = 8u;
        int n = 0;
        VAConfigID cfg = VA_INVALID_ID;
        VASurfaceID surf = VA_INVALID_SURFACE;
        VAContextID vactx = VA_INVALID_ID;
        VABufferID bs_buf = VA_INVALID_ID, pic_buf = VA_INVALID_ID;
        VAImage derived, copy_img;
        VADRMPRIMESurfaceDescriptor prime;
        uint8_t *p = NULL, *img_p = NULL;
        struct pb_va_driver *drv;
        struct pb_va_surface *s;
        VASurfaceStatus sst = VASurfaceSkipped;

        memset(&ctx, 0, sizeof(ctx));
        memset(&vt, 0, sizeof(vt));
        ctx.vtable = &vt;
        hw.next_va = UINT32_C(0x60000000);
        hw.wait_rc = 0;

        CHECK(pb_va_init_with_ops(&ctx, 7, &ops) == VA_STATUS_SUCCESS);
        drv = (struct pb_va_driver *)ctx.pDriverData;
        CHECK(drv != NULL && strstr(ctx.str_vendor, "Poulsback") != NULL);

        CHECK(vt.vaQueryConfigProfiles(&ctx, profiles, &n) == VA_STATUS_SUCCESS && n == 2);
        CHECK(vt.vaQueryConfigEntrypoints(&ctx, VAProfileMPEG2Main, eps, &n) == VA_STATUS_SUCCESS &&
              n == 1 && eps[0] == VAEntrypointVLD);
        /* Unsupported profile increments refusal counter cleanly. */
        CHECK(vt.vaQueryConfigEntrypoints(&ctx, VAProfileH264High, eps, &n) ==
              VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
        CHECK(drv->counters.refused_profile == 1u);

        cattr.type = VAConfigAttribRTFormat;
        CHECK(vt.vaGetConfigAttributes(&ctx, VAProfileMPEG2Main, VAEntrypointVLD, &cattr, 1) ==
                  VA_STATUS_SUCCESS &&
              cattr.value == VA_RT_FORMAT_YUV420);
        CHECK(vt.vaCreateConfig(&ctx, VAProfileMPEG2Main, VAEntrypointVLD, &cattr, 1, &cfg) ==
              VA_STATUS_SUCCESS);

        CHECK(vt.vaQuerySurfaceAttributes(&ctx, cfg, sattrs, &num_sattrs) == VA_STATUS_SUCCESS &&
              num_sattrs == 6u && sattrs[3].type == VASurfaceAttribMaxWidth &&
              sattrs[3].value.value.i == 1920 && sattrs[5].type == VASurfaceAttribMaxHeight &&
              sattrs[5].value.value.i == 1088);
        /* The memory types are the ones vaCreateSurfaces imports (va.h SETTABLE); it imports
         * none, so the list is GETTABLE only. DRM_PRIME_2 stays in it: GStreamer reads the value
         * (not the flags) for its DMABuf caps; export callers call vaExportSurfaceHandle. */
        CHECK(sattrs[1].type == VASurfaceAttribMemoryType &&
              sattrs[1].flags == VA_SURFACE_ATTRIB_GETTABLE &&
              (uint32_t)sattrs[1].value.value.i ==
                  (VA_SURFACE_ATTRIB_MEM_TYPE_VA | VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2));
        {
            /* The second surface's syncobj refused: no id of the three names a surface, and
             * nothing created stays. */
            VASurfaceID three[3] = {7u, 7u, 7u};
            const uint32_t syncobjs = hw.live_syncobjs;
            hw.fail_syncobj_at = hw.syncobj_creates + 2u;
            CHECK(vt.vaCreateSurfaces(&ctx, 64, 48, VA_RT_FORMAT_YUV420, 3, three) ==
                  VA_STATUS_ERROR_ALLOCATION_FAILED);
            hw.fail_syncobj_at = 0u;
            CHECK(three[0] == VA_INVALID_SURFACE && three[1] == VA_INVALID_SURFACE &&
                  three[2] == VA_INVALID_SURFACE && hw.live_syncobjs == syncobjs);
        }
        CHECK(vt.vaCreateSurfaces(&ctx, 64, 48, VA_RT_FORMAT_YUV420, 1, &surf) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateContext(&ctx, cfg, 64, 48, 0, &surf, 1, &vactx) == VA_STATUS_SUCCESS);

        /* Verify DRM_PRIME_2 export: SEPARATE_LAYERS (R8 + GR88) and COMPOSED_LAYERS (NV12). */
        CHECK(vt.vaExportSurfaceHandle(&ctx, surf, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                       VA_EXPORT_SURFACE_READ_ONLY |
                                           VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &prime) == VA_STATUS_SUCCESS);
        CHECK(prime.num_objects == 1u && prime.objects[0].fd == 42 &&
              prime.objects[0].drm_format_modifier == DRM_FORMAT_MOD_LINEAR);
        CHECK(prime.num_layers == 2u && prime.layers[0].drm_format == DRM_FORMAT_R8 &&
              prime.layers[0].pitch[0] == 512u && prime.layers[0].offset[0] == 0u &&
              prime.layers[1].drm_format == DRM_FORMAT_GR88 && prime.layers[1].pitch[0] == 512u &&
              prime.layers[1].offset[0] == 512u * 64u);

        CHECK(vt.vaExportSurfaceHandle(&ctx, surf, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                       VA_EXPORT_SURFACE_READ_ONLY |
                                           VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &prime) == VA_STATUS_SUCCESS);
        CHECK(prime.num_layers == 1u && prime.layers[0].drm_format == DRM_FORMAT_NV12 &&
              prime.layers[0].num_planes == 2u && prime.layers[0].offset[1] == 512u * 64u);

        /* Zero-copy vaDeriveImage write + vaGetImage readback verification. */
        if (cycle == 0u) {
            VAImageFormat fmt;
            memset(&fmt, 0, sizeof(fmt));
            fmt.fourcc = VA_FOURCC_NV12;
            CHECK(vt.vaDeriveImage(&ctx, surf, &derived) == VA_STATUS_SUCCESS);
            CHECK(derived.pitches[0] == 512u && derived.offsets[1] == 512u * 64u);
            /* vaCreateImage at the surface's size has the derived layout: GStreamer's va
             * allocator sets its buffer metas from vaCreateImage and maps through
             * vaDeriveImage (seen on the Q550). */
            CHECK(vt.vaCreateImage(&ctx, &fmt, 64, 48, &copy_img) == VA_STATUS_SUCCESS);
            CHECK(copy_img.pitches[0] == derived.pitches[0] &&
                  copy_img.pitches[1] == derived.pitches[1] &&
                  copy_img.offsets[0] == derived.offsets[0] &&
                  copy_img.offsets[1] == derived.offsets[1] &&
                  copy_img.data_size == derived.data_size);
            CHECK(vt.vaDestroyImage(&ctx, copy_img.image_id) == VA_STATUS_SUCCESS);
            CHECK(vt.vaMapBuffer(&ctx, derived.buf, (void **)&p) == VA_STATUS_SUCCESS);
            p[5u * 512u + 7u] = 0x5au;
            p[512u * 64u + 2u * 512u + 6u] = 0xa5u;
            CHECK(vt.vaUnmapBuffer(&ctx, derived.buf) == VA_STATUS_SUCCESS);

            CHECK(vt.vaCreateImage(&ctx, &fmt, 64, 48, &copy_img) == VA_STATUS_SUCCESS);
            CHECK(vt.vaGetImage(&ctx, surf, 0, 0, 64, 48, copy_img.image_id) == VA_STATUS_SUCCESS);
            CHECK(vt.vaMapBuffer(&ctx, copy_img.buf, (void **)&img_p) == VA_STATUS_SUCCESS);
            CHECK(img_p[5u * copy_img.pitches[0] + 7u] == 0x5au);
            CHECK(img_p[copy_img.offsets[1] + 2u * copy_img.pitches[1] + 6u] == 0xa5u);
            CHECK(vt.vaUnmapBuffer(&ctx, copy_img.buf) == VA_STATUS_SUCCESS);
            CHECK(vt.vaDestroyImage(&ctx, copy_img.image_id) == VA_STATUS_SUCCESS);
            CHECK(vt.vaDestroyImage(&ctx, derived.image_id) == VA_STATUS_SUCCESS);

            /* Slice data and param buffers live in CPU memory; EndPicture packs slices into
             * the persistent per-slot WC bs_ring BO (zero per-slice/per-frame BO allocs). */
            CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, 128, 1, NULL, &bs_buf) ==
                  VA_STATUS_SUCCESS);
            CHECK(!pb_va_lookup_buffer(drv, bs_buf)->is_gpu_bo);
            CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, 32, 1, NULL,
                                    &pic_buf) == VA_STATUS_SUCCESS);
            CHECK(!pb_va_lookup_buffer(drv, pic_buf)->is_gpu_bo);

            /* Syncobj status mapping: Rendering -> Ready / DecodingError. */
            s = pb_va_lookup_surface(drv, surf);
            s->submitted = true;
            hw.wait_rc = 1;
            CHECK(vt.vaQuerySurfaceStatus(&ctx, surf, &sst) == VA_STATUS_SUCCESS &&
                  sst == VASurfaceRendering);
            hw.wait_rc = -5;
            CHECK(vt.vaSyncSurface(&ctx, surf) == VA_STATUS_ERROR_DECODING_ERROR);
        }

        /* Intentionally leave resources allocated on some cycles to verify vaTerminate cleanup. */
        if ((cycle & 1u) == 0u) {
            CHECK(vt.vaDestroyContext(&ctx, vactx) == VA_STATUS_SUCCESS);
            CHECK(vt.vaDestroySurfaces(&ctx, &surf, 1) == VA_STATUS_SUCCESS);
            CHECK(vt.vaDestroyConfig(&ctx, cfg) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
        CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
    }
}

static bool has_bo_access(const struct mock_hw *hw, uint32_t handle, bool expect_write)
{
    uint32_t i;
    for (i = 0; i < hw->last_submit.bo_count; ++i)
        if (hw->last_bos[i].handle == handle)
            return hw->last_bos[i].write == expect_write;
    return false;
}

/* The last value the submitted command stream writes to REG: a front-end register's offset from the
 * MTX, or a RENDEC destination, whose chunk's later words follow. With MSVDX_CMD_SR_SETUP or
 * MSVDX_CMD_SLLDMA the last such command instead. SLICE limits the search to one slice, ANY_SLICE
 * does not. NULL without one. Walks the commands, so a value that looks like a register or an
 * opcode is never taken for one, and checks that each message has its slice. */
#define ANY_SLICE UINT32_MAX
static const uint8_t *cmd_find_in(const struct mock_hw *hw, uint32_t reg, uint32_t slice)
{
    const uint8_t *found = NULL, *p = hw->last_cmdbuf, *const end = p + hw->last_submit.msg_offset;
    for (uint32_t slices = 0; slices < hw->last_submit.msg_count;) {
        const uint32_t op = rd32(p) & MSVDX_CMD_OP_MASK, count = rd32(p) & 0xfffffu;
        const bool wanted = slice == ANY_SLICE || slice == slices;
        uint32_t words = 1u;
        switch (op) {
        case MSVDX_CMD_HEADER:
            words = 4u;
            break;
        case MSVDX_CMD_HEADER_VC1:
            words = 6u;
            break;
        case MSVDX_CMD_SR_SETUP:
            words = 3u;
            break;
        case MSVDX_CMD_REGVALPAIR_WRITE:
            words = 1u + 2u * count;
            for (uint32_t i = 0; i < count; ++i)
                if (wanted && rd32(p + 4u + 8u * i) == reg)
                    found = p + 8u + 8u * i;
            break;
        case MSVDX_CMD_RENDEC_WRITE:
            words = 1u + count;
            CHECK(rd32(p + 4u * count) == MSVDX_RENDEC_SLICE_SEP);
            for (uint32_t i = 3u, n; i < count; i += 1u + n) { /* after the two header words */
                const uint32_t head = rd32(p + 4u * i), dest = ((head >> 4) & 0xfffu) << 2;
                CHECK((head & 0xfu) == MSVDX_RENDEC_CHUNK_TYPE);
                n = ((head >> 16) + 1u) / 2u;
                CHECK(n && i + n < count);
                if (wanted && reg >= dest && reg < dest + 4u * n)
                    found = p + 4u * (i + 1u) + (reg - dest);
            }
            break;
        case MSVDX_CMD_COMPLETION:
            ++slices;
            break;
        default: /* one word; a conditional skip's commands follow it */
            CHECK(op == MSVDX_CMD_CONDITIONAL_SKIP || op == MSVDX_CMD_LLDMA ||
                  op == MSVDX_CMD_SLLDMA);
        }
        if (wanted && reg == op)
            found = p;
        p += 4u * words;
        CHECK(p <= end);
    }
    return found;
}

static const uint8_t *cmd_find(const struct mock_hw *hw, uint32_t reg)
{
    return cmd_find_in(hw, reg, ANY_SLICE);
}

/* The value cmd_find finds. */
static uint32_t cmd_reg(const struct mock_hw *hw, uint32_t reg)
{
    const uint8_t *value = cmd_find(hw, reg);
    CHECK(value);
    return rd32(value);
}

static const struct pb_va_context *pack_context(struct pb_va_driver *drv, VAContextID id)
{
    return (const struct pb_va_context *)PB_VA_LOOKUP(drv, contexts, PB_VA_ID_TAG_CONTEXT, id);
}

/* The DMA command at CMD copies UNITS units from SRC to the register DEST in one transfer. */
static void check_dma(const struct mock_hw *hw, const uint8_t *cmd, uint32_t src, uint32_t dest,
                      uint32_t units)
{
    const uint32_t at = ((rd32(cmd) & 0x0fffffffu) << 4) - hw->last_cmd_va;
    CHECK(at <= hw->last_cmd_size - MSVDX_LLDMA_DESC_BYTES);
    const uint8_t *desc = hw->last_cmdbuf + at;
    CHECK(rd32(desc + 24u) == src && rd32(desc + 8u) == dest);
    CHECK(rd32(desc + 4u) >> 31 && (rd32(desc + 4u) & 0xffffu) == units);
}

/* The address of the one BO of RING that the submission lists. */
static uint32_t pack_ring_va(const struct mock_hw *hw,
                             const struct pb_va_bo ring[PB_VA_CMDBUF_RING_LEN])
{
    uint32_t va = 0;
    for (uint32_t i = 0; i < PB_VA_CMDBUF_RING_LEN; ++i)
        if (ring[i].handle && has_bo_access(hw, ring[i].handle, false)) {
            CHECK(!va);
            va = ring[i].gpu_va;
        }
    CHECK(va);
    return va;
}

/* The bitstream setup at SETUP starts BIT_OFF bits into the UNITS bytes at SRC. */
static void check_bitstream(const struct mock_hw *hw, const uint8_t *setup, uint32_t src,
                            uint32_t units, uint32_t bit_off)
{
    CHECK(setup && rd32(setup + 4u) == bit_off && rd32(setup + 8u) == units);
    check_dma(hw, setup + 12u, src, 0x0820u, units);
}

/* The 16 reference bases name the COUNT surfaces of REFS in order, then TARGET. */
static void check_ref_bases(const struct mock_hw *hw, struct pb_va_driver *drv,
                            const VASurfaceID *refs, uint32_t count, VASurfaceID target)
{
    for (uint32_t i = 0; i < 16u; ++i) {
        const struct pb_va_surface *s = pb_va_lookup_surface(drv, i < count ? refs[i] : target);
        const uint32_t reg = MSVDX_BE_CMD_REG(MSVDX_CMDS_REF_PIC_BASES) + 8u * i;
        CHECK(cmd_reg(hw, reg) == s->bo.gpu_va &&
              cmd_reg(hw, reg + 4u) == s->bo.gpu_va + s->chroma_offset);
    }
}

/* A 64x64 MPEG-2 decoder on the mock: config, three surfaces, one context. */
static struct pb_va_driver *mpeg2_open(struct mock_hw *hw, struct pb_va_ops *ops,
                                       struct VADriverContext *ctx, struct VADriverVTable *vt,
                                       uint16_t chip_id, uint32_t stride_mask, VASurfaceID *surfs,
                                       VAContextID *vactx)
{
    VAConfigAttrib cattr = {VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420};
    VAConfigID cfg = VA_INVALID_ID;

    memset(hw, 0, sizeof(*hw));
    memset(ctx, 0, sizeof(*ctx));
    memset(vt, 0, sizeof(*vt));
    ctx->vtable = vt;
    hw->info.present = true;
    hw->info.fw_ready = true;
    hw->info.chip_id = chip_id;
    hw->info.stride_mask = stride_mask;
    hw->info.codec_caps = PB_VA_CAP_MPEG2;
    hw->next_va = UINT32_C(0x60000000);
    *ops = make_ops(hw);

    CHECK(pb_va_init_with_ops(ctx, 7, ops) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateConfig(ctx, VAProfileMPEG2Main, VAEntrypointVLD, &cattr, 1, &cfg) ==
          VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateSurfaces(ctx, 64, 64, VA_RT_FORMAT_YUV420, 3, surfs) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateContext(ctx, cfg, 64, 64, VA_PROGRESSIVE, surfs, 3, vactx) ==
          VA_STATUS_SUCCESS);
    return (struct pb_va_driver *)ctx->pDriverData;
}

/* 4-slice MPEG-2 I-picture with custom IQ matrix; slice i reads bs[16i, 16i+16). */
static void mpeg2_inputs(VAPictureParameterBufferMPEG2 *pic, VAIQMatrixBufferMPEG2 *iq,
                         VASliceParameterBufferMPEG2 *sps, uint8_t *bs)
{
    uint32_t i;
    memset(pic, 0, sizeof(*pic));
    pic->horizontal_size = 64;
    pic->vertical_size = 64;
    pic->forward_reference_picture = VA_INVALID_SURFACE;
    pic->backward_reference_picture = VA_INVALID_SURFACE;
    pic->picture_coding_type = 1; /* I */
    pic->f_code = 0xffff;
    pic->picture_coding_extension.bits.picture_structure = 3;
    pic->picture_coding_extension.bits.frame_pred_frame_dct = 1;
    pic->picture_coding_extension.bits.progressive_frame = 1;
    pic->picture_coding_extension.bits.is_first_field = 1;

    memset(iq, 0, sizeof(*iq));
    iq->load_intra_quantiser_matrix = 1;
    iq->load_non_intra_quantiser_matrix = 1;
    for (i = 0; i < 64u; ++i) {
        iq->intra_quantiser_matrix[i] = (uint8_t)(8u + i);
        iq->non_intra_quantiser_matrix[i] = (uint8_t)(16u + i);
    }

    memset(sps, 0, 4u * sizeof(*sps));
    memset(bs, 0x55, 128u);
    for (i = 0; i < 4u; ++i) {
        sps[i].slice_data_size = 16u;
        sps[i].slice_data_offset = i * 16u;
        sps[i].slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
        sps[i].macroblock_offset = 38u;
        sps[i].slice_vertical_position = i;
        sps[i].quantiser_scale_code = 4;
    }
}

/* The four MPEG-2 input buffers, kept by the caller until after vaEndPicture. */
static void mpeg2_buffers(struct VADriverContext *ctx, VAContextID vactx,
                          VAPictureParameterBufferMPEG2 *pic, VAIQMatrixBufferMPEG2 *iq,
                          VASliceParameterBufferMPEG2 *sps, uint8_t *bs, VABufferID out[4]);

/* A slice whose macroblock_offset is past its data is refused (INVALID_PARAMETER, nothing
 * submitted), as VC-1's is; its last bit is still taken. */
static void test_mpeg2_slice_offset_bound(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID surfs[3] = {VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE};
    VAContextID vactx = VA_INVALID_ID;
    VAPictureParameterBufferMPEG2 pic;
    VAIQMatrixBufferMPEG2 iq;
    VASliceParameterBufferMPEG2 sps[4];
    uint8_t bs[128];
    VABufferID b4[4];
    struct pb_va_driver *drv =
        mpeg2_open(&hw, &ops, &ctx, &vt, 0x8108u, POULSBO_STRIDES, surfs, &vactx);
    const uint32_t refused = drv->counters.refused_op;
    mpeg2_inputs(&pic, &iq, sps, bs);
    sps[2].macroblock_offset = 16u * 8u;
    mpeg2_buffers(&ctx, vactx, &pic, &iq, sps, bs, b4);
    CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[0]) == VA_STATUS_SUCCESS);
    CHECK(vt.vaRenderPicture(&ctx, vactx, b4, 4) == VA_STATUS_SUCCESS);
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(!hw.submit_count && drv->counters.refused_op == refused + 1u);
    sps[2].macroblock_offset = 16u * 8u - 1u;
    mpeg2_buffers(&ctx, vactx, &pic, &iq, sps, bs, b4);
    CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[0]) == VA_STATUS_SUCCESS);
    CHECK(vt.vaRenderPicture(&ctx, vactx, b4, 4) == VA_STATUS_SUCCESS);
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(hw.submit_count == 1u);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* A surface destroyed while its job is still pending after the wait: the ring slot's bitstream may
 * still be read, so the next picture in the slot gets another BO. A finished job's BO is reused. */
static void test_mpeg2_destroy_pending_surface(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID surfs[3] = {VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE};
    VAContextID vactx = VA_INVALID_ID;
    VAPictureParameterBufferMPEG2 pic;
    VAIQMatrixBufferMPEG2 iq;
    VASliceParameterBufferMPEG2 sps[4];
    uint8_t bs[128];
    VABufferID b4[4];
    struct pb_va_driver *drv =
        mpeg2_open(&hw, &ops, &ctx, &vt, 0x8108u, POULSBO_STRIDES, surfs, &vactx);
    struct pb_va_context *c =
        (struct pb_va_context *)PB_VA_LOOKUP(drv, contexts, PB_VA_ID_TAG_CONTEXT, vactx);
    static const uint8_t target[3] = {0u, 1u, 0u};
    struct pb_va_submit_bo bos[8];
    uint32_t bo_count = 0u;
    uint32_t i;
    CHECK(c != NULL);
    for (i = 0; i < 3u; ++i) {
        mpeg2_inputs(&pic, &iq, sps, bs);
        mpeg2_buffers(&ctx, vactx, &pic, &iq, sps, bs, b4);
        CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[target[i]]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaRenderPicture(&ctx, vactx, b4, 4) == VA_STATUS_SUCCESS);
        CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
        CHECK(c->cmd_ring_surface[i] == surfs[target[i]] && c->bs_ring[i].handle != 0u);
        CHECK(pb_va_ensure_bo(drv, &c->vc1_bp_ring[i], 4096u, bos, &bo_count, false));
    }
    hw.wait_rc = 1;
    CHECK(vt.vaDestroySurfaces(&ctx, &surfs[0], 1) == VA_STATUS_SUCCESS);
    hw.wait_rc = 0;
    for (i = 0; i < 3u; i += 2u) {
        CHECK(c->cmd_ring_surface[i] == VA_INVALID_SURFACE && c->bs_ring[i].handle == 0u);
        CHECK(c->vc1_bp_ring[i].handle == 0u);
    }
    CHECK(c->cmd_ring_surface[1] == surfs[1] && c->bs_ring[1].handle != 0u);
    CHECK(c->vc1_bp_ring[1].handle != 0u);
    CHECK(vt.vaDestroySurfaces(&ctx, &surfs[1], 1) == VA_STATUS_SUCCESS);
    CHECK(c->cmd_ring_surface[1] == VA_INVALID_SURFACE && c->bs_ring[1].handle != 0u);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

static void mpeg2_buffers(struct VADriverContext *ctx, VAContextID vactx,
                          VAPictureParameterBufferMPEG2 *pic, VAIQMatrixBufferMPEG2 *iq,
                          VASliceParameterBufferMPEG2 *sps, uint8_t *bs, VABufferID out[4])
{
    struct VADriverVTable *vt = ctx->vtable;
    CHECK(vt->vaCreateBuffer(ctx, vactx, VAPictureParameterBufferType, sizeof(*pic), 1, pic,
                             &out[0]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateBuffer(ctx, vactx, VAIQMatrixBufferType, sizeof(*iq), 1, iq, &out[1]) ==
          VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateBuffer(ctx, vactx, VASliceParameterBufferType, sizeof(sps[0]), 4, sps,
                             &out[2]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateBuffer(ctx, vactx, VASliceDataBufferType, 128u, 1, bs, &out[3]) ==
          VA_STATUS_SUCCESS);
}

static uint32_t live_buffers(const struct pb_va_driver *drv)
{
    uint32_t i, n = 0u;
    for (i = 0; i < PB_VA_MAX_BUFFERS; ++i)
        n += drv->buffers[i].hdr.in_use ? 1u : 0u;
    return n;
}

static void render_one(struct VADriverContext *ctx, VAContextID vactx, VABufferID id)
{
    CHECK(ctx->vtable->vaRenderPicture(ctx, vactx, &id, 1) == VA_STATUS_SUCCESS);
}

/* gst-vaapi renders each buffer and destroys it at once, one slice (parameters, then its own
 * data buffer) per call; the picture still reads them at vaEndPicture. Its command buffer must
 * equal the keep-until-end order's, and every destroyed buffer must be freed after the end. */
static void test_mpeg2_destroy_after_render(void)
{
    static uint8_t ref_cmd[PB_VA_CMDBUF_MAX_BYTES];
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID surfs[3] = {VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE};
    VAContextID vactx = VA_INVALID_ID;
    VABufferID pic_b, iq_b, sp_b, sd_b, held[2];
    VAPictureParameterBufferMPEG2 pic;
    VAIQMatrixBufferMPEG2 iq;
    VASliceParameterBufferMPEG2 sps[4];
    uint8_t bs[128];
    struct pb_va_driver *drv;
    uint32_t ref_size, base, i;

    /* Reference: every buffer kept until after vaEndPicture, one call. */
    drv = mpeg2_open(&hw, &ops, &ctx, &vt, 0x8108u, POULSBO_STRIDES, surfs, &vactx);
    mpeg2_inputs(&pic, &iq, sps, bs);
    {
        VABufferID b4[4];
        mpeg2_buffers(&ctx, vactx, &pic, &iq, sps, bs, b4);
        pic_b = b4[0];
        iq_b = b4[1];
        sp_b = b4[2];
        sd_b = b4[3];
    }
    CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[0]) == VA_STATUS_SUCCESS);
    {
        VABufferID bufs[4] = {pic_b, iq_b, sp_b, sd_b};
        CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 4) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(hw.submit_count == 1u && hw.last_cmd_size <= PB_VA_CMDBUF_MAX_BYTES);
    ref_size = hw.last_cmd_size;
    memcpy(ref_cmd, hw.last_cmdbuf, ref_size);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);

    /* gst-vaapi order: render, destroy; per slice its own parameters and data. */
    drv = mpeg2_open(&hw, &ops, &ctx, &vt, 0x8108u, POULSBO_STRIDES, surfs, &vactx);
    base = live_buffers(drv);
    CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[0]) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &pic_b) == VA_STATUS_SUCCESS);
    render_one(&ctx, vactx, pic_b);
    CHECK(vt.vaDestroyBuffer(&ctx, pic_b) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VAIQMatrixBufferType, sizeof(iq), 1, &iq, &iq_b) ==
          VA_STATUS_SUCCESS);
    render_one(&ctx, vactx, iq_b);
    CHECK(vt.vaDestroyBuffer(&ctx, iq_b) == VA_STATUS_SUCCESS);
    for (i = 0; i < 4u; ++i) {
        VASliceParameterBufferMPEG2 one = sps[i];
        one.slice_data_offset = 0u;
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceParameterBufferType, sizeof(one), 1, &one,
                                &held[0]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, 16u, 1, bs + i * 16u,
                                &held[1]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaRenderPicture(&ctx, vactx, held, 2) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroyBuffer(&ctx, held[0]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroyBuffer(&ctx, held[1]) == VA_STATUS_SUCCESS);
    }
    /* Destroyed while held: still allocated, but neither renderable nor destroyable again. */
    CHECK(drv->pending_buffers == 10u && live_buffers(drv) == base + 10u);
    CHECK(vt.vaDestroyBuffer(&ctx, pic_b) == VA_STATUS_ERROR_INVALID_BUFFER);
    CHECK(vt.vaRenderPicture(&ctx, vactx, &pic_b, 1) == VA_STATUS_ERROR_INVALID_BUFFER);
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(hw.submit_count == 1u && hw.last_cmd_size == ref_size &&
          memcmp(hw.last_cmdbuf, ref_cmd, ref_size) == 0);
    CHECK(drv->pending_buffers == 0u && live_buffers(drv) == base);
    CHECK(vt.vaDestroyBuffer(&ctx, pic_b) == VA_STATUS_ERROR_INVALID_BUFFER);

    /* A refused picture frees its held buffers too; a buffer nothing holds goes at once. */
    CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[1]) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &pic_b) == VA_STATUS_SUCCESS);
    render_one(&ctx, vactx, pic_b);
    CHECK(vt.vaDestroyBuffer(&ctx, pic_b) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VAIQMatrixBufferType, sizeof(iq), 1, &iq, &iq_b) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroyBuffer(&ctx, iq_b) == VA_STATUS_SUCCESS);
    CHECK(drv->pending_buffers == 1u && live_buffers(drv) == base + 1u);
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_ERROR_INVALID_PARAMETER); /* no slices */
    CHECK(drv->pending_buffers == 0u && live_buffers(drv) == base);

    /* A picture begun again without an end no longer holds its buffers. */
    CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[1]) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &pic_b) == VA_STATUS_SUCCESS);
    render_one(&ctx, vactx, pic_b);
    CHECK(vt.vaDestroyBuffer(&ctx, pic_b) == VA_STATUS_SUCCESS);
    CHECK(drv->pending_buffers == 1u);
    CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[1]) == VA_STATUS_SUCCESS);
    CHECK(drv->pending_buffers == 0u && live_buffers(drv) == base);

    /* Destroying the context ends its picture and frees what it held. */
    CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[1]) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &pic_b) == VA_STATUS_SUCCESS);
    render_one(&ctx, vactx, pic_b);
    CHECK(vt.vaDestroyBuffer(&ctx, pic_b) == VA_STATUS_SUCCESS);
    CHECK(drv->pending_buffers == 1u);
    CHECK(vt.vaDestroyContext(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(drv->pending_buffers == 0u && live_buffers(drv) == base);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

static void run_mpeg2_e2e_for_chip(uint16_t chip_id, uint32_t stride_mask, uint8_t *b_cmd_out,
                                   uint32_t *b_cmd_size_out, uint32_t *b_cmd_va_out,
                                   uint32_t *b_msg_off_out, uint32_t *b_msg_bytes_out)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID surfs[3] = {VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE};
    VAContextID vactx = VA_INVALID_ID;
    VABufferID pic_b, iq_b, sp_b, sd_b;
    VAPictureParameterBufferMPEG2 pic;
    VAIQMatrixBufferMPEG2 iq;
    VASliceParameterBufferMPEG2 sps[4];
    uint8_t bs[128];
    struct pb_va_driver *drv;
    uint32_t i;
    static const uint32_t batch_flags[4] = {0x2801u, 0x2800u, 0x2800u, 0x4800u};

    drv = mpeg2_open(&hw, &ops, &ctx, &vt, chip_id, stride_mask, surfs, &vactx);
    mpeg2_inputs(&pic, &iq, sps, bs);

    {
        VABufferID b4[4];
        mpeg2_buffers(&ctx, vactx, &pic, &iq, sps, bs, b4);
        pic_b = b4[0];
        iq_b = b4[1];
        sp_b = b4[2];
        sd_b = b4[3];
    }

    CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[0]) == VA_STATUS_SUCCESS);
    {
        VABufferID bufs[4] = {pic_b, iq_b, sp_b, sd_b};
        CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 4) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(hw.submit_count == 1u && hw.last_submit.msg_count == 4u &&
          drv->counters.pictures_submitted == 1u);

    /* All 4 FW_VA_RENDER messages decode strictly, with exact EMGD batch flags. */
    for (i = 0; i < 4u; ++i) {
        struct msvdx_message msg;
        CHECK(msvdx_message_decode(hw.last_cmdbuf + hw.last_submit.msg_offset +
                                       i * MSVDX_RENDER_BYTES,
                                   MSVDX_RENDER_BYTES, MSVDX_HOST_TO_MTX, &msg) == MSVDX_OK);
        CHECK(msg.message_id == MSVDX_RENDER_ID);
        CHECK(msg.payload.render.flags == batch_flags[i]);
        CHECK(msg.payload.render.last_mb == 0x0303u);
        CHECK(msg.payload.render.operating_mode == UINT32_C(0x04133000));
        CHECK(msg.payload.render.buffer_size > 0u &&
              msg.payload.render.buffer_size <= MSVDX_CMD_SEG_MAX_BYTES);
    }
    /* A raw MPEG-2 slice 0 opens with the job's address-register defaults
     * (one RENDEC block), then the 6-pair VLC register block (0x048008ec..093c) and the
     * table upload under CONDITIONAL_SKIP SAME_CONTEXT: loaded once per context, as
     * H.264. */
    {
        uint32_t rendec = rd32(hw.last_cmdbuf + 0u), vlc;
        CHECK((rendec & 0xf0000000u) == MSVDX_CMD_RENDEC_WRITE);
        vlc = 4u + (rendec & 0x000fffffu) * 4u;
        CHECK((rd32(hw.last_cmdbuf + vlc) & 0xfff00000u) ==
              (MSVDX_CMD_CONDITIONAL_SKIP | (MSVDX_SKIP_SAME_CONTEXT << 20)));
        vlc += 4u;
        CHECK(rd32(hw.last_cmdbuf + vlc) == (MSVDX_CMD_REGVALPAIR_WRITE | 6u));
        CHECK(rd32(hw.last_cmdbuf + vlc + 4u) == UINT32_C(0x048008ec));
        CHECK(rd32(hw.last_cmdbuf + vlc + 44u) == UINT32_C(0x0480093c));
    }
    /* The matrices in raster order, the non-intra one (16 + zigzag index) first, then the intra one
     * (8 + zigzag index): indices 0, 1, 5, 6 start the first row and 57, 58, 62, 63 end the last. */
    CHECK(cmd_reg(&hw, MSVDX_VEC_IQRAM_OFF) == UINT32_C(0x16151110));
    CHECK(cmd_reg(&hw, MSVDX_VEC_IQRAM_OFF + 60u) == UINT32_C(0x4f4e4a49));
    CHECK(cmd_reg(&hw, MSVDX_VEC_IQRAM_OFF + 64u) == UINT32_C(0x0e0d0908));
    CHECK(cmd_reg(&hw, MSVDX_VEC_IQRAM_OFF + 124u) == UINT32_C(0x47464241));
    /* A frame picture (bits 2:1) with frame_pred_frame_dct (bit 3); Main profile, MPEG-2. */
    CHECK(cmd_reg(&hw, MSVDX_FE_VEC_REG(MSVDX_VEC_MPEG2_FE_PPS0)) == 0x0eu);
    CHECK(cmd_reg(&hw, MSVDX_FE_VEC_REG(MSVDX_VEC_ENTDEC_FE_CTRL)) == 0x0bu);
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, surfs[0])->bo.handle, true));

    /* P-picture (surfs[1] ref surfs[0]) + B-picture (surfs[2] ref surfs[0], surfs[1]). */
    pic.picture_coding_type = 2; /* P */
    pic.forward_reference_picture = surfs[0];
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &pic_b) == VA_STATUS_SUCCESS);
    CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[1]) == VA_STATUS_SUCCESS);
    {
        VABufferID bufs[3] = {pic_b, sp_b, sd_b};
        CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 3) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, surfs[0])->bo.handle, false));
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, surfs[1])->bo.handle, true));

    pic.picture_coding_type = 3; /* B */
    pic.forward_reference_picture = surfs[0];
    pic.backward_reference_picture = surfs[1];
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &pic_b) == VA_STATUS_SUCCESS);
    CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[2]) == VA_STATUS_SUCCESS);
    {
        VABufferID bufs[3] = {pic_b, sp_b, sd_b};
        CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 3) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, surfs[0])->bo.handle, false));
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, surfs[1])->bo.handle, false));
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, surfs[2])->bo.handle, true));
    CHECK((rd32(hw.last_cmdbuf + 0u) & 0xf0000000u) != MSVDX_CMD_HEADER);
    CHECK(hw.last_cmd_size <= PB_VA_CMDBUF_MAX_BYTES);
    memcpy(b_cmd_out, hw.last_cmdbuf, hw.last_cmd_size);
    *b_cmd_size_out = hw.last_cmd_size;
    *b_cmd_va_out = hw.last_cmd_va;
    *b_msg_off_out = hw.last_submit.msg_offset;
    *b_msg_bytes_out = hw.last_submit.msg_bytes;

    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

static void test_mpeg2_end_picture_e2e(void)
{
    static uint8_t plb_cmdbuf[PB_VA_CMDBUF_MAX_BYTES];
    static uint8_t lnc_cmdbuf[PB_VA_CMDBUF_MAX_BYTES];
    uint32_t plb_size = 0u, plb_va = 0u, plb_msg_off = 0u, plb_msg_bytes = 0u;
    uint32_t lnc_size = 0u, lnc_va = 0u, lnc_msg_off = 0u, lnc_msg_bytes = 0u;

    /* One firmware: Poulsbo (0x8108) and Lincroft (0x4102) emit byte-identical
     * raw MPEG-2 command buffers and render messages (no CMD_HEADER 0x70000000). */
    run_mpeg2_e2e_for_chip(0x8108u, POULSBO_STRIDES, plb_cmdbuf, &plb_size, &plb_va, &plb_msg_off,
                           &plb_msg_bytes);
    run_mpeg2_e2e_for_chip(0x4102u, POULSBO_STRIDES | POULSBACK_VIDEO_STRIDE_1280, lnc_cmdbuf,
                           &lnc_size, &lnc_va, &lnc_msg_off, &lnc_msg_bytes);
    CHECK(lnc_va == plb_va && lnc_size == plb_size && lnc_msg_off == plb_msg_off &&
          lnc_msg_bytes == plb_msg_bytes);
    CHECK(memcmp(lnc_cmdbuf, plb_cmdbuf, plb_size) == 0);
}

static void test_h264_end_picture_e2e(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VAConfigAttrib cattr = {VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420};
    VAConfigID cfg = VA_INVALID_ID;
    VASurfaceID surfs[3] = {VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE};
    VAContextID vactx = VA_INVALID_ID;
    VABufferID pic_b, iq_b, sp_b, sd_b;
    VAPictureParameterBufferH264 pic;
    VAIQMatrixBufferH264 iq;
    VASliceParameterBufferH264 sp;
    uint8_t bs[256];
    struct pb_va_driver *drv;
    struct msvdx_message msg;
    uint32_t i;

    memset(&hw, 0, sizeof(hw));
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_H264;
    hw.next_va = UINT32_C(0x60000000);
    ops = make_ops(&hw);

    CHECK(pb_va_init_with_ops(&ctx, 7, &ops) == VA_STATUS_SUCCESS);
    drv = (struct pb_va_driver *)ctx.pDriverData;
    CHECK(vt.vaCreateConfig(&ctx, VAProfileH264High, VAEntrypointVLD, &cattr, 1, &cfg) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateSurfaces(&ctx, 1920, 1080, VA_RT_FORMAT_YUV420, 3, surfs) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, cfg, 1920, 1080, VA_PROGRESSIVE, surfs, 3, &vactx) ==
          VA_STATUS_SUCCESS);

    /* Verify lazy colocated BOs are not allocated until a surface is decoded. */
    CHECK(pb_va_lookup_surface(drv, surfs[0])->colocated_bo.handle == 0u);

    memset(&pic, 0, sizeof(pic));
    pic.CurrPic.picture_id = surfs[2];
    pic.CurrPic.TopFieldOrderCnt = 4;
    pic.CurrPic.BottomFieldOrderCnt = 4;
    pic.CurrPic.flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
    for (i = 0; i < 16u; ++i) {
        pic.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
        pic.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    pic.ReferenceFrames[0].picture_id = surfs[0];
    pic.ReferenceFrames[0].TopFieldOrderCnt = 0;
    pic.ReferenceFrames[0].BottomFieldOrderCnt = 0;
    pic.ReferenceFrames[0].flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
    pic.ReferenceFrames[1].picture_id = surfs[1];
    pic.ReferenceFrames[1].TopFieldOrderCnt = 8;
    pic.ReferenceFrames[1].BottomFieldOrderCnt = 8;
    pic.ReferenceFrames[1].flags = VA_PICTURE_H264_LONG_TERM_REFERENCE;
    pic.picture_width_in_mbs_minus1 = 119; /* 1920 / 16 - 1 */
    pic.picture_height_in_mbs_minus1 = 67; /* 1088 / 16 - 1 */
    pic.num_ref_frames = 2;
    pic.seq_fields.bits.chroma_format_idc = 1;
    pic.seq_fields.bits.frame_mbs_only_flag = 0;
    pic.seq_fields.bits.mb_adaptive_frame_field_flag = 1;
    pic.seq_fields.bits.direct_8x8_inference_flag = 1;
    pic.pic_fields.bits.entropy_coding_mode_flag = 1; /* CABAC */
    pic.pic_fields.bits.weighted_pred_flag = 1;
    pic.pic_fields.bits.weighted_bipred_idc = 1;
    pic.pic_fields.bits.transform_8x8_mode_flag = 1;

    memset(&iq, 16, sizeof(iq));
    memset(&sp, 0, sizeof(sp));
    sp.slice_data_size = 64u;
    sp.slice_data_offset = 0u;
    sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    sp.slice_data_bit_offset = 24u;
    sp.first_mb_in_slice = 0u;
    sp.slice_type = 6u; /* B-slice encoded as 5+1 to verify %5 normalization */
    sp.direct_spatial_mv_pred_flag = 1u;
    sp.num_ref_idx_l0_active_minus1 = 0u;
    sp.num_ref_idx_l1_active_minus1 = 0u;
    sp.luma_log2_weight_denom = 5u;
    sp.chroma_log2_weight_denom = 5u;
    sp.luma_weight_l0[0] = 32;
    sp.luma_weight_l1[0] = 32;
    for (i = 0; i < 32u; ++i) {
        sp.RefPicList0[i].picture_id = VA_INVALID_SURFACE;
        sp.RefPicList0[i].flags = VA_PICTURE_H264_INVALID;
        sp.RefPicList1[i].picture_id = VA_INVALID_SURFACE;
        sp.RefPicList1[i].flags = VA_PICTURE_H264_INVALID;
    }
    sp.RefPicList0[0] = pic.ReferenceFrames[0];
    sp.RefPicList1[0] = pic.ReferenceFrames[1];
    memset(bs, 0xaa, sizeof(bs));

    /* A slice header longer than its data (slice_data_bit_offset past the 64 bytes): refused,
     * nothing submitted (the same bound MPEG-4's shared slice start applies). */
    {
        VASliceParameterBufferH264 past = sp;
        past.slice_data_bit_offset = 64u * 8u;
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                                &pic_b) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VAIQMatrixBufferType, sizeof(iq), 1, &iq, &iq_b) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceParameterBufferType, sizeof(past), 1, &past,
                                &sp_b) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, sizeof(bs), 1, bs, &sd_b) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[2]) == VA_STATUS_SUCCESS);
        {
            VABufferID bufs[4] = {pic_b, iq_b, sp_b, sd_b};
            CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 4) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_ERROR_INVALID_PARAMETER);
        CHECK(!hw.submit_count);
    }

    CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &pic_b) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VAIQMatrixBufferType, sizeof(iq), 1, &iq, &iq_b) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceParameterBufferType, sizeof(sp), 1, &sp, &sp_b) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, sizeof(bs), 1, bs, &sd_b) ==
          VA_STATUS_SUCCESS);

    CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[2]) == VA_STATUS_SUCCESS);
    {
        VABufferID bufs[4] = {pic_b, iq_b, sp_b, sd_b};
        CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 4) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(hw.submit_count == 1u && hw.last_submit.msg_count == 1u);

    /* Validate FW_VA_RENDER envelope: MBAFF flag set, 1080p last_mb=0x4377, fits in 2 KiB seg. */
    CHECK(msvdx_message_decode(hw.last_cmdbuf + hw.last_submit.msg_offset, MSVDX_RENDER_BYTES,
                               MSVDX_HOST_TO_MTX, &msg) == MSVDX_OK);
    CHECK((msg.payload.render.flags & MSVDX_RENDER_FLAG_H264_MBAFF) != 0u);
    CHECK(msg.payload.render.last_mb == 0x4377u);
    CHECK(msg.payload.render.buffer_size > 0u &&
          msg.payload.render.buffer_size <= MSVDX_CMD_SEG_MAX_BYTES);

    /* Verify CMD_HEADER + preload save/restore + CONDITIONAL_SKIP + RBDU SR_SETUP + MC_CACHE. */
    CHECK(rd32(hw.last_cmdbuf + 0u) == MSVDX_CMD_HEADER);
    CHECK(rd32(hw.last_cmdbuf + 8u) >= hw.last_cmd_va + hw.last_cmd_size / 8u * 6u);
    CHECK(rd32(hw.last_cmdbuf + 12u) >= hw.last_cmd_va + hw.last_cmd_size / 8u * 6u);
    /* The header is followed by the address-register defaults (one RENDEC block). */
    CHECK((rd32(hw.last_cmdbuf + 16u) & 0xf0000000u) == MSVDX_CMD_RENDEC_WRITE);
    CHECK((rd32(hw.last_cmdbuf + 20u + (rd32(hw.last_cmdbuf + 16u) & 0x000fffffu) * 4u) &
           0xfff00000u) == (MSVDX_CMD_CONDITIONAL_SKIP | (MSVDX_SKIP_SAME_CONTEXT << 20)));
    CHECK(cmd_reg(&hw, MSVDX_CMD_SR_SETUP) == (MSVDX_CMD_SR_SETUP | MSVDX_SR_FLAG_RBDU_EXTRACT));
    /* 120 macroblocks wide (less 1), 4:2:0 (bit 9), direct_8x8_inference (bit 10), High (3 in bits
     * 13:12), the client's scaling lists (bit 18 clear). */
    CHECK(cmd_reg(&hw, MSVDX_FE_VEC_REG(MSVDX_VEC_H264_FE_SPS0)) == 0x3677u);
    CHECK(cmd_reg(&hw, MSVDX_BE_CMD_REG(MSVDX_CMDS_MC_CACHE_CFG)) == MSVDX_H264_MC_CACHE_CFG);
    check_ref_bases(&hw, drv, surfs, 2u, surfs[2]);
    /* Target & colocated ref got lazy colocated BOs and appear in submit BO list. */
    CHECK(pb_va_lookup_surface(drv, surfs[2])->colocated_bo.handle != 0u);
    CHECK(pb_va_lookup_surface(drv, surfs[1])->colocated_bo.handle != 0u);
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, surfs[2])->bo.handle, true));
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, surfs[0])->bo.handle, false));
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, surfs[1])->bo.handle, false));
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, surfs[2])->colocated_bo.handle, true));
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, surfs[1])->colocated_bo.handle, false));

    /* Main profile with non-NULL IQ matrix must still set DEFAULT_MATRIX_FLAG (bit 18) and
     * replace unused DPB slots with valid mapped surface VAs (the target's). */
    {
        VAConfigID main_cfg = VA_INVALID_ID;
        VAContextID main_ctx = VA_INVALID_ID;
        CHECK(vt.vaCreateConfig(&ctx, VAProfileH264Main, VAEntrypointVLD, &cattr, 1, &main_cfg) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateContext(&ctx, main_cfg, 1920, 1080, VA_PROGRESSIVE, surfs, 3, &main_ctx) ==
              VA_STATUS_SUCCESS);
        pic.num_ref_frames = 4; /* leaves slots 2..3 unused in DPB */
        CHECK(vt.vaCreateBuffer(&ctx, main_ctx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                                &pic_b) == VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, main_ctx, surfs[2]) == VA_STATUS_SUCCESS);
        {
            VABufferID bufs[4] = {pic_b, iq_b, sp_b, sd_b};
            CHECK(vt.vaRenderPicture(&ctx, main_ctx, bufs, 4) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaEndPicture(&ctx, main_ctx) == VA_STATUS_SUCCESS);
        CHECK(cmd_reg(&hw, MSVDX_FE_VEC_REG(MSVDX_VEC_H264_FE_SPS0)) & (UINT32_C(1) << 18));
        check_ref_bases(&hw, drv, surfs, 2u, surfs[2]);

        /* Command-ring wrap waits on previous slot occupant before overwriting its cmd BO. */
        hw.wait_calls = 0u;
        hw.wait_rc = 0;
        for (i = 0; i < PB_VA_CMDBUF_RING_LEN; ++i) {
            CHECK(vt.vaBeginPicture(&ctx, main_ctx, surfs[2]) == VA_STATUS_SUCCESS);
            {
                VABufferID bufs[4] = {pic_b, iq_b, sp_b, sd_b};
                CHECK(vt.vaRenderPicture(&ctx, main_ctx, bufs, 4) == VA_STATUS_SUCCESS);
            }
            CHECK(vt.vaEndPicture(&ctx, main_ctx) == VA_STATUS_SUCCESS);
        }
        CHECK(hw.wait_calls == 1u);
        CHECK(vt.vaDestroyContext(&ctx, main_ctx) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroyConfig(&ctx, main_cfg) == VA_STATUS_SUCCESS);
    }

    /* FMO (num_slice_groups_minus1 > 0) refused cleanly with counter. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    pic.num_slice_groups_minus1 = 1u;
#pragma GCC diagnostic pop
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &pic_b) == VA_STATUS_SUCCESS);
    CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[2]) == VA_STATUS_SUCCESS);
    {
        VABufferID bufs[3] = {pic_b, sp_b, sd_b};
        CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 3) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(drv->counters.refused_op == 2u /* and the long slice header */);

    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

struct fake_drm_state {
    uint32_t info_caps;
    uint32_t info_chip;  /* 0: 0x8108 (Poulsbo) */
    uint32_t kernel_abi; /* 0: current video ABI */
    uint32_t reply_abi;  /* 0: echo the accepted video ABI */
    int eintr_left;
    bool fail_mmap;
    int wait_errno;
    int sync_export_errno, sync_import_errno;
    int fence_status;
    uint32_t fence_count;    /* fences in the syncobj's sync file: 0 reads as 1 */
    int fence_member_status; /* the last one's status when there are several */
    int bo_sync_export_errno;
    int bo_fence_status;
    int bo_poll_rc, last_bo_poll_ms;
    uint32_t bo_poll_calls, bo_poll_advance_ms, bo_sync_exports, syncobj_imports;
    int last_import_fd;
    uint32_t last_exported, last_imported; /* syncobj handles */
    uint32_t last_bo_sync_flags;
    uint32_t closed_handles;
    uint32_t munmap_calls;
    uint32_t closed_fds;
    int64_t last_wait_deadline;
    int display_wait_errno;
    uint32_t info_reset_gen;
    uint32_t display_waits;
    int64_t last_display_wait_timeout;
    struct poulsback_video_submit last_submit;
    struct poulsback_video_bo last_submit_bos[4];
    struct poulsback_bo_create last_create; /* as the driver sent it */
    /* Staged reads: views and stages created, the 2D context and SUBMIT_2D. */
    uint32_t view_reply_size, views, stages, contexts, contexts_destroyed;
    int submit_2d_errno, context_errno;
    int gpu_info_errno; /* GPU_INFO's refusal, else its caps */
    uint32_t gpu_caps;
    struct poulsback_submit_2d last_2d;
    struct poulsback_submit_bo last_2d_bos[4];
    struct poulsback_2d_surface last_2d_surfaces[6];
    struct poulsback_2d_op last_2d_ops[3];
    uint8_t fake_page[4096];
};

static struct fake_drm_state *g_fake_drm;

/* VIDEO_INFO's caps: what every kernel reports, and with its firmware ready. */
#define INFO_CAPS                                                                                  \
    (POULSBACK_VIDEO_CAP_PRESENT | POULSBACK_VIDEO_CAP_RESET_GEN |                                 \
     POULSBACK_VIDEO_CAP_SUBMIT_LIMITS)
#define INFO_READY (INFO_CAPS | POULSBACK_VIDEO_CAP_FW_READY | POULSBACK_VIDEO_CAP_CODECS)
#define INFO_ALL_CODECS                                                                            \
    (POULSBACK_VIDEO_CAP_CODEC_MPEG2 | POULSBACK_VIDEO_CAP_CODEC_H264 |                            \
     POULSBACK_VIDEO_CAP_CODEC_MPEG4 | POULSBACK_VIDEO_CAP_CODEC_VC1)

static int fake_sys_ioctl(int fd, unsigned long req, void *arg)
{
    struct fake_drm_state *s = g_fake_drm;
    if (s->eintr_left > 0) {
        --s->eintr_left;
        errno = EINTR;
        return -1;
    }
    if (req == DRM_IOCTL_PB_VIDEO_INFO) {
        struct poulsback_video_info *info = (struct poulsback_video_info *)arg;
        uint32_t kernel_abi = s->kernel_abi ? s->kernel_abi : POULSBACK_VIDEO_ABI;
        CHECK(fd == 42 && info->abi == POULSBACK_VIDEO_ABI && info->flags == 0u);
        if (info->abi != kernel_abi) {
            errno = EINVAL;
            return -1;
        }
        if (s->reply_abi)
            info->abi = s->reply_abi;
        info->caps = s->info_caps;
        info->chip_id = s->info_chip ? s->info_chip : 0x8108u;
        info->core_id = 0x04050002u;
        info->core_rev = 0x00010200u;
        info->stride_mask = POULSBO_STRIDES;
        info->reset_gen = s->info_reset_gen;
        info->max_msgs = POULSBACK_VIDEO_SUBMIT_MAX_MSGS_LARGE;
        info->max_cmd_bytes = POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES_LARGE;
        return 0;
    }
    if (req == DRM_IOCTL_PB_GPU_INFO) {
        struct poulsback_gpu_info *gpu = (struct poulsback_gpu_info *)arg;
        const struct poulsback_gpu_info query = {.abi = POULSBACK_GPU_INFO_ABI};
        CHECK(fd == 42 && !memcmp(gpu, &query, sizeof(query)));
        if (s->gpu_info_errno) {
            errno = s->gpu_info_errno;
            return -1;
        }
        gpu->caps = s->gpu_caps;
        return 0;
    }
    if (req == DRM_IOCTL_PB_BO_CREATE) {
        struct poulsback_bo_create *c = (struct poulsback_bo_create *)arg;
        s->last_create = *c;
        if (c->flags & POULSBACK_BO_VIEW_2D) {
            CHECK(c->abi == POULSBACK_BO_ABI && c->bo_class == POULSBACK_BO_CLASS_2D);
            ++s->views;
            c->handle = 66u;
            c->gpu_va = 0xd0001000u;
            if (s->view_reply_size)
                c->size = s->view_reply_size;
            return 0;
        }
        if (c->bo_class == POULSBACK_BO_CLASS_2D) {
            CHECK(c->abi == POULSBACK_BO_ABI);
            ++s->stages;
            c->handle = 77u;
            c->gpu_va = 0xd0400000u;
            c->mmap_offset = 0x100000u;
            return 0;
        }
        CHECK(c->abi == POULSBACK_BO_ABI && c->bo_class == POULSBACK_BO_CLASS_GENERAL);
        c->handle = 77u;
        c->gpu_va = 0x62000000u;
        c->mmap_offset = 0x100000u;
        return 0;
    }
    if (req == DRM_IOCTL_GEM_CLOSE) {
        struct drm_gem_close *cl = (struct drm_gem_close *)arg;
        CHECK(cl->handle == 77u || cl->handle == 66u);
        ++s->closed_handles;
        return 0;
    }
    if (req == DRM_IOCTL_PRIME_HANDLE_TO_FD) {
        struct drm_prime_handle *p = (struct drm_prime_handle *)arg;
        CHECK((p->handle == 77u || p->handle == 88u) && p->flags == (DRM_CLOEXEC | DRM_RDWR));
        p->fd = 99;
        return 0;
    }
    if (req == DMA_BUF_IOCTL_EXPORT_SYNC_FILE) {
        struct dma_buf_export_sync_file *sync = (struct dma_buf_export_sync_file *)arg;
        CHECK(fd == 99 && sync->fd == -1);
        ++s->bo_sync_exports;
        s->last_bo_sync_flags = sync->flags;
        if (s->bo_sync_export_errno) {
            errno = s->bo_sync_export_errno;
            return -1;
        }
        sync->fd = 102;
        return 0;
    }
    if (req == DRM_IOCTL_SYNCOBJ_CREATE) {
        struct drm_syncobj_create *c = (struct drm_syncobj_create *)arg;
        CHECK(c->flags == DRM_SYNCOBJ_CREATE_SIGNALED);
        c->handle = 55u;
        return 0;
    }
    if (req == DRM_IOCTL_SYNCOBJ_DESTROY) {
        struct drm_syncobj_destroy *d = (struct drm_syncobj_destroy *)arg;
        CHECK(d->handle == 55u);
        return 0;
    }
    if (req == DRM_IOCTL_SYNCOBJ_WAIT) {
        struct drm_syncobj_wait *w = (struct drm_syncobj_wait *)arg;
        CHECK(w->count_handles == 1u && w->flags == DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL);
        s->last_wait_deadline = w->timeout_nsec;
        if (s->wait_errno) {
            errno = s->wait_errno;
            return -1;
        }
        return 0;
    }
    if (req == DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD) {
        struct drm_syncobj_handle *h = (struct drm_syncobj_handle *)arg;
        CHECK((h->handle == 55u || h->handle == 56u) &&
              h->flags == DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE);
        s->last_exported = h->handle;
        if (s->sync_export_errno) {
            errno = s->sync_export_errno;
            return -1;
        }
        h->fd = 101;
        return 0;
    }
    if (req == DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE) {
        struct drm_syncobj_handle *h = (struct drm_syncobj_handle *)arg;
        CHECK(fd == 42 && (h->handle == 55u || h->handle == 56u) &&
              (h->fd == 101 || h->fd == 102) &&
              h->flags == DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE);
        ++s->syncobj_imports;
        s->last_import_fd = h->fd;
        s->last_imported = h->handle;
        if (s->sync_import_errno) {
            errno = s->sync_import_errno;
            return -1;
        }
        return 0;
    }
    if (req == SYNC_IOC_FILE_INFO) {
        struct sync_file_info *fi = (struct sync_file_info *)arg;
        struct sync_fence_info *f = (struct sync_fence_info *)(uintptr_t)fi->sync_fence_info;
        if (fd == 102) {
            CHECK(fi->num_fences == 0u);
            fi->status = s->bo_fence_status;
            fi->num_fences = 2u;
            return 0;
        }
        const uint32_t count = s->fence_count ? s->fence_count : 1u;
        CHECK(fd == 101 && (fi->num_fences == 0u || fi->num_fences == count));
        fi->status = s->fence_status;
        if (fi->num_fences) {
            for (uint32_t i = 0; i < count; i++)
                f[i].status = i && i == count - 1u ? s->fence_member_status : s->fence_status;
        }
        fi->num_fences = count;
        return 0;
    }
    if (req == DRM_IOCTL_PB_BO_DISPLAY_WAIT) {
        struct poulsback_bo_display_wait *w = (struct poulsback_bo_display_wait *)arg;
        CHECK(fd == 42 && w->abi == POULSBACK_BO_ABI && w->handle == 77u && !w->reserved[0] &&
              !w->reserved[1]);
        s->display_waits++;
        s->last_display_wait_timeout = w->timeout_ns;
        if (s->display_wait_errno) {
            errno = s->display_wait_errno;
            if (errno == EINTR) { /* the time left written back; the retry waits for the rest */
                w->timeout_ns /= 2;
                s->display_wait_errno = 0;
            }
            return -1;
        }
        return 0;
    }
    if (req == DRM_IOCTL_PB_CONTEXT_CREATE) {
        struct poulsback_context_create *c = (struct poulsback_context_create *)arg;
        CHECK(fd == 42 && c->abi == POULSBACK_EXEC_ABI && !c->flags && !c->handle);
        if (s->context_errno) {
            errno = s->context_errno;
            return -1;
        }
        ++s->contexts;
        c->handle = 5u;
        return 0;
    }
    if (req == DRM_IOCTL_PB_CONTEXT_DESTROY) {
        struct poulsback_context_destroy *d = (struct poulsback_context_destroy *)arg;
        CHECK(fd == 42 && d->abi == POULSBACK_EXEC_ABI && d->handle == 5u);
        ++s->contexts_destroyed;
        return 0;
    }
    if (req == DRM_IOCTL_PB_SUBMIT_2D) {
        const struct poulsback_submit_2d *j = (const struct poulsback_submit_2d *)arg;
        CHECK(fd == 42 && ((j->bo_count == 2u && j->surface_count == 4u && j->op_count == 2u) ||
                           (j->bo_count == 4u && j->surface_count == 6u && j->op_count == 3u)));
        s->last_2d = *j;
        memset(s->last_2d_bos, 0, sizeof(s->last_2d_bos));
        memset(s->last_2d_surfaces, 0, sizeof(s->last_2d_surfaces));
        memset(s->last_2d_ops, 0, sizeof(s->last_2d_ops));
        memcpy(s->last_2d_bos, (const void *)(uintptr_t)j->bos,
               j->bo_count * sizeof(*s->last_2d_bos));
        memcpy(s->last_2d_surfaces, (const void *)(uintptr_t)j->surfaces,
               j->surface_count * sizeof(*s->last_2d_surfaces));
        memcpy(s->last_2d_ops, (const void *)(uintptr_t)j->ops,
               j->op_count * sizeof(*s->last_2d_ops));
        if (s->submit_2d_errno) {
            errno = s->submit_2d_errno;
            return -1;
        }
        return 0;
    }
    if (req == DRM_IOCTL_PB_VIDEO_SUBMIT) {
        const struct poulsback_video_submit *sub = (const struct poulsback_video_submit *)arg;
        CHECK(sub->abi == POULSBACK_VIDEO_ABI && sub->bo_count <= 4u);
        s->last_submit = *sub;
        memcpy(s->last_submit_bos, (const void *)(uintptr_t)sub->bos,
               sub->bo_count * sizeof(s->last_submit_bos[0]));
        return 0;
    }
    errno = ENOTTY;
    return -1;
}

static void *fake_sys_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t offset)
{
    (void)addr;
    CHECK(fd == 42 && len == 4096u && prot == (PROT_READ | PROT_WRITE) && flags == MAP_SHARED &&
          offset == 0x100000);
    return g_fake_drm->fail_mmap ? MAP_FAILED : (void *)g_fake_drm->fake_page;
}

static int fake_sys_munmap(void *addr, size_t len)
{
    CHECK(addr == (void *)g_fake_drm->fake_page && len == 4096u);
    ++g_fake_drm->munmap_calls;
    return 0;
}

static int fake_sys_close(int fd)
{
    CHECK(fd == 99 || fd == 101 || fd == 102);
    ++g_fake_drm->closed_fds;
    return 0;
}

static int fake_sys_clock_ns(uint64_t *out_ns)
{
    *out_ns = 1000000000ULL +
              (uint64_t)g_fake_drm->bo_poll_calls * g_fake_drm->bo_poll_advance_ms * 1000000u;
    return 0;
}

static int fake_sys_poll_sync_file(int fd, int timeout_ms)
{
    CHECK(fd == 102 && timeout_ms >= 0);
    ++g_fake_drm->bo_poll_calls;
    g_fake_drm->last_bo_poll_ms = timeout_ms;
    return g_fake_drm->bo_poll_rc;
}

extern VAStatus __vaDriverInit_1_0(VADriverContextP ctx);

static void test_drm_transport(void)
{
    struct fake_drm_state st;
    struct pb_va_drm_syscalls sys = {
        fake_sys_ioctl, fake_sys_mmap,     fake_sys_munmap,
        fake_sys_close, fake_sys_clock_ns, fake_sys_poll_sync_file,
    };
    struct pb_va_ops ops = pb_va_drm_make_ops(&sys);
    struct pb_va_info info;
    struct pb_va_bo bo;
    uint32_t sync_h = 0;
    struct pb_va_submit_bo sbos[2] = {{77u, true}, {88u, false}};
    struct pb_va_submit sub;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    struct drm_state bad_drm = {-1, 0, {0}};

    memset(&st, 0, sizeof(st));
    g_fake_drm = &st;

    /* Probe info: EINTR retried, ready succeeds, missing FW or wedged refused. */
    st.info_caps = INFO_READY | INFO_ALL_CODECS;
    st.gpu_caps = POULSBACK_GPU_CAP_ENGINE | POULSBACK_GPU_CAP_2D;
    st.eintr_left = 1;
    CHECK(ops.probe_info(ops.user, 42, &info) && info.present && info.fw_ready);
    CHECK(info.chip_id == 0x8108u && info.core_id == 0x04050002u &&
          info.stride_mask == POULSBO_STRIDES &&
          info.codec_caps == (PB_VA_CAP_MPEG2 | PB_VA_CAP_H264 | PB_VA_CAP_MPEG4 | PB_VA_CAP_VC1) &&
          info.max_msgs == 1024u && info.max_cmd_bytes == 524288u);
    st.info_chip = 0x4102u;
    CHECK(ops.probe_info(ops.user, 42, &info) && info.chip_id == 0x4102u &&
          info.codec_caps == (PB_VA_CAP_MPEG2 | PB_VA_CAP_H264 | PB_VA_CAP_MPEG4 | PB_VA_CAP_VC1));
    st.info_chip = 0u;
    /* The kernel says whether there is a 2D core; one from before the question (EINVAL) has it, and
     * after any other error the driver does not start. */
    CHECK(!info.no_2d_core);
    st.gpu_caps = POULSBACK_GPU_CAP_ENGINE;
    CHECK(ops.probe_info(ops.user, 42, &info) && info.no_2d_core);
    st.gpu_info_errno = EINVAL;
    CHECK(ops.probe_info(ops.user, 42, &info) && !info.no_2d_core);
    st.gpu_info_errno = EIO;
    CHECK(!ops.probe_info(ops.user, 42, &info));
    st.gpu_info_errno = 0;
    st.gpu_caps |= POULSBACK_GPU_CAP_2D;
    /* Only the codecs that the kernel names. */
    st.info_caps = INFO_READY | POULSBACK_VIDEO_CAP_CODEC_MPEG2;
    CHECK(ops.probe_info(ops.user, 42, &info) && info.codec_caps == PB_VA_CAP_MPEG2);
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    CHECK(pb_va_init_with_ops(&ctx, 42, &ops) == VA_STATUS_SUCCESS);
    {
        VAProfile profiles[16];
        VAConfigAttrib attr = {VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420};
        VAConfigID cfg = VA_INVALID_ID;
        int i, n = 0;
        /* MPEG-2's two, and video processing (the DRM ops' 3D draw) */
        CHECK(vt.vaQueryConfigProfiles(&ctx, profiles, &n) == VA_STATUS_SUCCESS && n == 3);
        for (i = 0; i < n; ++i)
            CHECK(profiles[i] == VAProfileMPEG2Simple || profiles[i] == VAProfileMPEG2Main ||
                  profiles[i] == VAProfileNone);
        CHECK(vt.vaCreateConfig(&ctx, VAProfileH264Main, VAEntrypointVLD, &attr, 1, &cfg) ==
              VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
        CHECK(vt.vaCreateConfig(&ctx, VAProfileMPEG4AdvancedSimple, VAEntrypointVLD, &attr, 1,
                                &cfg) == VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
        CHECK(vt.vaCreateConfig(&ctx, VAProfileVC1Advanced, VAEntrypointVLD, &attr, 1, &cfg) ==
              VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
        CHECK(vt.vaCreateConfig(&ctx, VAProfileMPEG2Main, VAEntrypointVLD, &attr, 1, &cfg) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    }
    CHECK(pb_va_codec_caps_from_info(POULSBACK_VIDEO_CAP_CODECS) == 0u);
    st.info_caps = INFO_CAPS;
    CHECK(!ops.probe_info(ops.user, 42, &info));
    st.info_caps = INFO_READY | INFO_ALL_CODECS | POULSBACK_VIDEO_CAP_WEDGED;
    CHECK(!ops.probe_info(ops.user, 42, &info));
    /* The reset state reaches VA, also from a refused (HOLD or not ready) answer. */
    st.info_reset_gen = 9u;
    st.info_caps = INFO_READY | POULSBACK_VIDEO_CAP_RETAINED;
    CHECK(ops.probe_info(ops.user, 42, &info) && info.reset_pending && info.reset_gen == 9u &&
          !info.wedged);
    st.info_caps = INFO_CAPS | POULSBACK_VIDEO_CAP_WEDGED | POULSBACK_VIDEO_CAP_RETAINED;
    CHECK(!ops.probe_info(ops.user, 42, &info) && info.wedged && !info.fw_ready &&
          info.reset_pending && info.reset_gen == 9u);
    st.info_caps = INFO_CAPS;
    CHECK(!ops.probe_info(ops.user, 42, &info) && info.present && !info.wedged && !info.fw_ready &&
          !info.reset_pending);
    st.info_reset_gen = 0u;
    /* A kernel that does not report the reset state or the submit limits is refused. */
    static const uint32_t needed[] = {POULSBACK_VIDEO_CAP_RESET_GEN,
                                      POULSBACK_VIDEO_CAP_SUBMIT_LIMITS};
    for (uint32_t i = 0; i < 2u; ++i) {
        st.info_caps = (INFO_READY | INFO_ALL_CODECS) & ~needed[i];
        memset(&info, 0, sizeof(info));
        CHECK(!ops.probe_info(ops.user, 42, &info) && !info.present && info.old_kernel);
        memset(&ctx, 0, sizeof(ctx));
        memset(&vt, 0, sizeof(vt));
        ctx.vtable = &vt;
        ctx.error_callback = keep_va_error;
        g_va_error[0] = '\0';
        CHECK(pb_va_init_with_ops(&ctx, 42, &ops) == VA_STATUS_ERROR_OPERATION_FAILED);
        CHECK(!ctx.pDriverData && !vt.vaQueryConfigProfiles);
        CHECK(!strcmp(g_va_error,
                      "poulsback: the kernel module is older than this driver; update it\n"));
    }
    st.info_caps = INFO_READY | INFO_ALL_CODECS;
    st.kernel_abi = 1u;
    CHECK(!ops.probe_info(ops.user, 42, &info));
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    CHECK(pb_va_init_with_ops(&ctx, 42, &ops) == VA_STATUS_ERROR_OPERATION_FAILED);
    CHECK(!ctx.pDriverData && !vt.vaQueryConfigProfiles);
    st.kernel_abi = 0u;
    st.reply_abi = 1u;
    CHECK(!ops.probe_info(ops.user, 42, &info));
    st.reply_abi = 0u;

    /* BO alloc + mmap failure cleans up GEM handle; normal alloc + export + free succeeds. */
    st.fail_mmap = true;
    CHECK(!ops.bo_alloc(ops.user, 42, 4096u, true, &bo));
    CHECK(st.closed_handles == 1u);
    st.fail_mmap = false;
    CHECK(ops.bo_alloc(ops.user, 42, 4096u, true, &bo));
    CHECK(bo.handle == 77u && bo.gpu_va == 0x62000000u && bo.cpu == (void *)st.fake_page);
    CHECK(ops.bo_export_dmabuf(ops.user, 42, bo.handle) == 99);
    CHECK(st.last_create.bo_class == POULSBACK_BO_CLASS_GENERAL &&
          st.last_create.flags == POULSBACK_BO_CPU_WC && st.last_create.size == 4096u);
    ops.bo_free(ops.user, 42, &bo);
    CHECK(st.munmap_calls == 1u && st.closed_handles == 2u && bo.handle == 0u);
    CHECK(ops.bo_alloc(ops.user, 42, 4096u, false, &bo));
    CHECK(st.last_create.bo_class == POULSBACK_BO_CLASS_GENERAL && !st.last_create.flags);
    ops.bo_free(ops.user, 42, &bo);
    /* A surface without a 2D core: the same in the class of images. */
    CHECK(ops.bo_alloc_image(ops.user, 42, 4096u, &bo) && bo.cpu == (void *)st.fake_page);
    CHECK(st.last_create.bo_class == POULSBACK_BO_CLASS_2D &&
          st.last_create.flags == POULSBACK_BO_CPU_WC && st.last_create.size == 4096u);
    ops.bo_free(ops.user, 42, &bo);
    /* vaPutSurface targets: 2D class, unmapped, write-combining only for scan-out. */
    for (uint32_t scanout = 0; scanout < 2u; ++scanout) {
        CHECK(ops.bo_alloc_target(ops.user, 42, 4096u, scanout != 0u, &bo) && !bo.cpu);
        CHECK(st.last_create.bo_class == POULSBACK_BO_CLASS_2D &&
              st.last_create.flags == (scanout ? POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC : 0u));
        ops.bo_free(ops.user, 42, &bo);
    }
    st.stages = 0u;

    /* Syncobj create, poll busy/ready + error propagation on timeout_ns=0, blocking wait + ENOENT. */
    CHECK(ops.syncobj_create(ops.user, 42, &sync_h) && sync_h == 55u);
    st.wait_errno = ETIME;
    CHECK(ops.syncobj_wait(ops.user, 42, sync_h, 0u) == 1 && st.last_wait_deadline == 0);
    st.wait_errno = EAGAIN;
    CHECK(ops.syncobj_wait(ops.user, 42, sync_h, 0u) == -EAGAIN);
    st.wait_errno = 0;
    st.fence_status = -EIO;
    CHECK(ops.syncobj_wait(ops.user, 42, sync_h, 0u) == -EIO && st.closed_fds == 1u);
    st.fence_status = 1;
    CHECK(ops.syncobj_wait(ops.user, 42, sync_h, 500000000ULL) == 0);
    CHECK(st.last_wait_deadline == 1500000000LL && st.closed_fds == 2u);
    st.fence_status = -EIO;
    CHECK(ops.syncobj_wait(ops.user, 42, sync_h, 500000000ULL) == -EIO && st.closed_fds == 3u);
    st.sync_export_errno = ENOENT;
    CHECK(ops.syncobj_wait(ops.user, 42, sync_h, 500000000ULL) == 0 && st.closed_fds == 3u);
    /* A fence array (writers on two contexts): every member's status counts. */
    const uint32_t closed = st.closed_fds;
    st.sync_export_errno = 0;
    st.fence_count = 3u, st.fence_status = 0, st.fence_member_status = 1;
    CHECK(ops.syncobj_wait(ops.user, 42, sync_h, 500000000ULL) == 0 &&
          st.closed_fds == closed + 1u);
    st.fence_member_status = -EIO;
    CHECK(ops.syncobj_wait(ops.user, 42, sync_h, 500000000ULL) == -EIO &&
          st.closed_fds == closed + 2u);
    /* The signalled array's own status carries a member's error: no member read needed. */
    st.fence_status = -EIO, st.fence_member_status = 1;
    CHECK(ops.syncobj_wait(ops.user, 42, sync_h, 500000000ULL) == -EIO &&
          st.closed_fds == closed + 3u);
    st.fence_count = 0u, st.fence_status = -EIO, st.sync_export_errno = ENOENT;
    st.closed_fds = closed;
    ops.syncobj_destroy(ops.user, 42, sync_h);

    /* Observe completed reservation errors and share one wait budget across BOs. */
    st.bo_poll_rc = 1;
    st.bo_poll_advance_ms = 400u;
    st.bo_fence_status = 1;
    CHECK(ops.bo_wait(ops.user, 42, sbos, 1u, 2000u) == 0 &&
          st.last_bo_sync_flags == DMA_BUF_SYNC_RW && st.last_bo_poll_ms == 2000 &&
          st.closed_fds == 5u);
    CHECK(ops.bo_wait(ops.user, 42, sbos, 2u, 2000u) == 0 &&
          st.last_bo_sync_flags == DMA_BUF_SYNC_READ && st.last_bo_poll_ms == 1600 &&
          st.closed_fds == 9u);
    st.bo_poll_rc = 0;
    CHECK(ops.bo_wait(ops.user, 42, sbos, 2u, 2000u) == 1 && st.closed_fds == 11u);
    st.bo_poll_rc = 1;
    st.bo_fence_status = -EIO;
    CHECK(ops.bo_wait(ops.user, 42, sbos, 2u, 2000u) == -EIO && st.closed_fds == 13u);
    st.bo_sync_export_errno = ENOTTY;
    CHECK(ops.bo_wait(ops.user, 42, sbos, 2u, 2000u) == -ENOTTY && st.closed_fds == 14u);
    CHECK(st.bo_sync_exports == 6u);

    /* Submit marshalling. */
    memset(&sub, 0, sizeof(sub));
    sub.context_id = 9u;
    sub.cmd_bo_handle = 77u;
    sub.msg_offset = 3584u;
    sub.msg_count = 2u;
    sub.msg_bytes = 64u;
    sub.bos = sbos;
    sub.bo_count = 2u;
    sub.out_syncobj = 55u;
    CHECK(ops.submit(ops.user, 42, &sub) == 0);
    CHECK(st.last_submit.context_id == 9u && st.last_submit.cmd_bo_handle == 77u &&
          st.last_submit.msg_count == 2u && st.last_submit.msg_bytes == 64u &&
          st.last_submit.bo_count == 2u && st.last_submit.out_syncobj == 55u);
    CHECK(st.last_submit_bos[0].handle == 77u &&
          st.last_submit_bos[0].flags == POULSBACK_VIDEO_BO_WRITE);
    CHECK(st.last_submit_bos[1].handle == 88u && st.last_submit_bos[1].flags == 0u);

    /* __vaDriverInit_1_0 rejects missing/negative DRM fd before touching ioctl. */
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    CHECK(__vaDriverInit_1_0(&ctx) == VA_STATUS_ERROR_INVALID_PARAMETER);
    ctx.drm_state = &bad_drm;
    CHECK(__vaDriverInit_1_0(&ctx) == VA_STATUS_ERROR_INVALID_PARAMETER);
    /* VPP's output fence: the BO's pending writes (a reader's view) as one sync file, imported
     * into the surface's syncobj; both fds closed. A failed export imports nothing. */
    {
        const uint32_t fds = st.closed_fds, exports = st.bo_sync_exports;
        st.bo_sync_export_errno = 0;
        CHECK(ops.bo_fence_to_syncobj(ops.user, 42, 77u, 55u) == 0);
        CHECK(st.bo_sync_exports == exports + 1u && st.last_bo_sync_flags == DMA_BUF_SYNC_READ &&
              st.syncobj_imports == 1u && st.last_imported == 55u && st.closed_fds == fds + 2u);
        st.bo_sync_export_errno = EBUSY;
        CHECK(ops.bo_fence_to_syncobj(ops.user, 42, 77u, 55u) == -EBUSY);
        CHECK(st.syncobj_imports == 1u && st.closed_fds == fds + 3u);
        st.bo_sync_export_errno = 0;
        st.sync_import_errno = ENOMEM; /* a failed import: both fds closed too */
        CHECK(ops.bo_fence_to_syncobj(ops.user, 42, 77u, 55u) == -ENOMEM);
        CHECK(st.syncobj_imports == 2u && st.closed_fds == fds + 5u);
        st.sync_import_errno = 0;
    }
    /* A split picture's part fences: SRC's sync file imported into DST, its fd closed; a failed
     * export imports nothing, a failed import is reported. */
    {
        const uint32_t fds = st.closed_fds, imports = st.syncobj_imports;
        st.sync_export_errno = 0;
        CHECK(ops.syncobj_transfer(ops.user, 42, 55u, 56u) == 0);
        CHECK(st.syncobj_imports == imports + 1u && st.last_import_fd == 101 &&
              st.closed_fds == fds + 1u);
        CHECK(st.last_exported == 56u && st.last_imported == 55u);
        st.sync_export_errno = EMFILE;
        CHECK(ops.syncobj_transfer(ops.user, 42, 55u, 56u) == -EMFILE);
        CHECK(st.syncobj_imports == imports + 1u && st.closed_fds == fds + 1u);
        st.sync_export_errno = 0;
        st.sync_import_errno = ENOMEM;
        CHECK(ops.syncobj_transfer(ops.user, 42, 55u, 56u) == -ENOMEM);
        CHECK(st.syncobj_imports == imports + 2u && st.closed_fds == fds + 2u);
        st.sync_import_errno = 0;
    }
    /* The overlay release: the display wait's answers. */
    CHECK(ops.bo_display_wait(ops.user, 42, 77u, 50000000u) == 0 &&
          st.last_display_wait_timeout == 50000000);
    st.display_wait_errno = ETIMEDOUT;
    CHECK(ops.bo_display_wait(ops.user, 42, 77u, 0u) == 1 && st.last_display_wait_timeout == 0);
    st.display_wait_errno = EINTR;
    const uint32_t waits = st.display_waits;
    CHECK(ops.bo_display_wait(ops.user, 42, 77u, 50000000u) == 0 &&
          st.display_waits == waits + 2u && st.last_display_wait_timeout == 25000000);
    st.display_wait_errno = ENOENT;
    CHECK(ops.bo_display_wait(ops.user, 42, 77u, 0u) == -ENOENT);
    st.display_wait_errno = 0;
    /* Staged reads. The view: BO_CREATE VIEW_2D in the 2D class naming the parent; a reply of
     * another size is closed (EIO). The stage: a mapped 2D-class BO without flags. */
    {
        struct pb_va_bo view = {0}, stage = {0};
        const uint32_t closes = st.closed_handles;
        uint32_t ctx_2d = 0;
        CHECK(ops.bo_view_2d(ops.user, 42, 77u, 8192u, &view) == 0 && st.views == 1u);
        CHECK(st.last_create.flags == POULSBACK_BO_VIEW_2D && st.last_create.parent == 77u &&
              st.last_create.size == 8192u && !st.last_create.reserved[1] &&
              !st.last_create.reserved[2] && !st.last_create.reserved[3]);
        CHECK(view.handle == 66u && view.gpu_va == 0xd0001000u && view.size == 8192u && !view.cpu);
        st.view_reply_size = 4096u;
        CHECK(ops.bo_view_2d(ops.user, 42, 77u, 8192u, &view) == -EIO &&
              st.closed_handles == closes + 1u);
        st.view_reply_size = 0u;
        CHECK(ops.bo_alloc_stage(ops.user, 42, 4096u, &stage) && st.stages == 1u &&
              st.last_create.bo_class == POULSBACK_BO_CLASS_2D && !st.last_create.flags &&
              stage.cpu == st.fake_page && stage.gpu_va == 0xd0400000u);
        st.context_errno = ENOSPC; /* a refused context reads as none */
        CHECK(ops.context_2d_create(ops.user, 42) == 0u && !st.contexts);
        st.context_errno = 0;
        CHECK((ctx_2d = ops.context_2d_create(ops.user, 42)) == 5u);
        /* COPY at x 8 width 16 of rows 3 to 7 (stride 512, chroma at 64 rows): luma (2, 3, 4,
         * 5) and chroma rows 1 to 3 as (2, 1, 4, 3) in ARGB8888 views, dst first. */
        const struct pb_va_copy_2d c = {66u, 77u, 512u, 512u * 64u, 8u, 3u, 16u, 5u, 0u, 0u, 0u};
        CHECK(ops.copy_2d(ops.user, 42, 5u, 55u, &c) == 0);
        CHECK(st.last_2d.abi == POULSBACK_EXEC_ABI && st.last_2d.context == 5u &&
              st.last_2d.out_syncobj == 55u && !st.last_2d.in_syncobj && !st.last_2d.flags);
        CHECK(st.last_2d_bos[0].handle == 77u && st.last_2d_bos[1].handle == 66u);
        for (uint32_t i = 0; i < 4u; ++i)
            CHECK(st.last_2d_surfaces[i].bo == i / 2u &&
                  st.last_2d_surfaces[i].offset == (i & 1u ? 512u * 64u : 0u) &&
                  st.last_2d_surfaces[i].stride == 512u && st.last_2d_surfaces[i].width == 128u &&
                  st.last_2d_surfaces[i].height == (i & 1u ? 32u : 64u) &&
                  st.last_2d_surfaces[i].format == POULSBACK_2D_ARGB8888);
        CHECK(st.last_2d_ops[0].kind == POULSBACK_2D_COPY && st.last_2d_ops[0].rop == 3u &&
              st.last_2d_ops[0].dst == 0u && st.last_2d_ops[0].src == 2u &&
              st.last_2d_ops[0].rect.x == 2 && st.last_2d_ops[0].rect.y == 3 &&
              st.last_2d_ops[0].rect.width == 4u && st.last_2d_ops[0].rect.height == 5u &&
              st.last_2d_ops[0].src_x == 2 && st.last_2d_ops[0].src_y == 3);
        CHECK(st.last_2d_ops[1].dst == 1u && st.last_2d_ops[1].src == 3u &&
              st.last_2d_ops[1].rect.x == 2 && st.last_2d_ops[1].rect.y == 1 &&
              st.last_2d_ops[1].rect.width == 4u && st.last_2d_ops[1].rect.height == 3u &&
              st.last_2d_ops[1].src_x == 2 && st.last_2d_ops[1].src_y == 1);
        /* With linear rows (a VC-1 skip's co-located parameters): a third op in the same job,
         * rows of 4096 bytes between two more views (bos 2 and 3), dst first. */
        {
            const struct pb_va_copy_2d lin = {.dst = 66u,
                                              .src = 77u,
                                              .stride = 512u,
                                              .chroma_offset = 512u * 64u,
                                              .width = 512u,
                                              .height = 64u,
                                              .linear_dst = 88u,
                                              .linear_src = 99u,
                                              .linear_rows = 7u};
            CHECK(ops.copy_2d(ops.user, 42, 5u, 55u, &lin) == 0);
            CHECK(st.last_2d.bo_count == 4u && st.last_2d.surface_count == 6u &&
                  st.last_2d.op_count == 3u && st.last_2d_bos[2].handle == 88u &&
                  st.last_2d_bos[3].handle == 99u);
            CHECK(st.last_2d_surfaces[4].bo == 2u && st.last_2d_surfaces[5].bo == 3u &&
                  st.last_2d_surfaces[4].stride == 4096u && st.last_2d_surfaces[4].width == 1024u &&
                  st.last_2d_surfaces[4].height == 7u && st.last_2d_surfaces[5].height == 7u &&
                  !st.last_2d_surfaces[4].offset);
            CHECK(st.last_2d_ops[2].kind == POULSBACK_2D_COPY && st.last_2d_ops[2].dst == 4u &&
                  st.last_2d_ops[2].src == 5u && st.last_2d_ops[2].rect.width == 1024u &&
                  st.last_2d_ops[2].rect.height == 7u && !st.last_2d_ops[2].src_x);
            const struct pb_va_copy_2d half = {.dst = 66u,
                                               .src = 77u,
                                               .stride = 512u,
                                               .chroma_offset = 512u * 64u,
                                               .width = 512u,
                                               .height = 64u,
                                               .linear_dst = 88u};
            memset(&st.last_2d, 0, sizeof(st.last_2d));
            CHECK(ops.copy_2d(ops.user, 42, 5u, 55u, &half) == -EINVAL && !st.last_2d.abi);
        }
        /* The kernel's answer passes through as -errno; unaligned bytes never reach it. */
        st.submit_2d_errno = EOPNOTSUPP;
        CHECK(ops.copy_2d(ops.user, 42, 5u, 55u, &c) == -EOPNOTSUPP);
        st.submit_2d_errno = 0;
        const struct pb_va_copy_2d odd = {66u, 77u, 512u, 512u * 64u, 6u, 3u, 16u, 5u, 0u, 0u, 0u};
        memset(&st.last_2d, 0, sizeof(st.last_2d));
        CHECK(ops.copy_2d(ops.user, 42, 5u, 55u, &odd) == -EINVAL && !st.last_2d.abi);
        ops.context_2d_destroy(ops.user, 42, 5u);
        CHECK(st.contexts == 1u && st.contexts_destroyed == 1u);
    }
    uint64_t fake_now = 0;
    CHECK(fake_sys_clock_ns(&fake_now) == 0 && ops.clock_ns(ops.user) == fake_now);
    g_fake_drm = NULL;
}

/* Every codec on both chips: the profiles, their VLD entrypoint and a config each. */
static void test_chip_profiles(void)
{
    struct fake_drm_state st = {
        .info_caps = INFO_READY | INFO_ALL_CODECS,
        .info_chip = 0x4102u,
    };
    struct pb_va_drm_syscalls sys = {
        fake_sys_ioctl, fake_sys_mmap,     fake_sys_munmap,
        fake_sys_close, fake_sys_clock_ns, fake_sys_poll_sync_file,
    };
    struct pb_va_ops ops = pb_va_drm_make_ops(&sys);
    struct VADriverVTable vt = {0};
    struct VADriverContext ctx = {.vtable = &vt};
    VAProfile profiles[11];
    VAConfigID cfg = VA_INVALID_ID;
    int n = 0;

    const uint32_t chips[] = {0x8108u, 0x4102u};
    const VAProfile expected[] = {
        VAProfileMPEG2Simple,
        VAProfileMPEG2Main,
        VAProfileH264ConstrainedBaseline,
        VAProfileH264Main,
        VAProfileH264High,
        VAProfileVC1Simple,
        VAProfileVC1Main,
        VAProfileVC1Advanced,
        VAProfileMPEG4Simple,
        VAProfileMPEG4AdvancedSimple,
        VAProfileNone, /* the DRM ops have the 3D draw: video processing */
    };

    g_fake_drm = &st;
    for (size_t chip = 0; chip < sizeof(chips) / sizeof(chips[0]); ++chip) {
        st.info_chip = chips[chip];
        CHECK(pb_va_init_with_ops(&ctx, 42, &ops) == VA_STATUS_SUCCESS);
        CHECK(vt.vaQueryConfigProfiles(&ctx, profiles, &n) == VA_STATUS_SUCCESS && n == 11);
        CHECK(memcmp(profiles, expected, sizeof(expected)) == 0);
        for (int i = 0; i < n; ++i) {
            VAEntrypoint entrypoint;
            int count = 0;
            CHECK(vt.vaQueryConfigEntrypoints(&ctx, profiles[i], &entrypoint, &count) ==
                  VA_STATUS_SUCCESS);
            CHECK(count == 1 && entrypoint == (profiles[i] == VAProfileNone ? VAEntrypointVideoProc
                                                                            : VAEntrypointVLD));
            CHECK(vt.vaCreateConfig(&ctx, profiles[i], entrypoint, NULL, 0, &cfg) ==
                  VA_STATUS_SUCCESS);
            CHECK(vt.vaDestroyConfig(&ctx, cfg) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaCreateConfig(&ctx, VAProfileVC1Advanced, VAEntrypointMoComp, NULL, 0, &cfg) ==
              VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT);
        CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    }
    g_fake_drm = NULL;
}

static void test_libva2_vtable_contract(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    struct pb_va_driver *drv;
    VASurfaceID surf = VA_INVALID_SURFACE;
    VABufferID buf = VA_INVALID_ID;
    VABufferType btype = 0;
    unsigned int bsize = 0, bnum = 0;
    VAImage img;
    VAImageFormat fmt = {.fourcc = VA_FOURCC_NV12};
    VASubpictureID subpic = 0;
    VADisplayAttribute dattr = {0};

    memset(&hw, 0, sizeof(hw));
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_MPEG2;
    hw.next_va = UINT32_C(0x60000000);
    ops = make_ops(&hw);
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    CHECK(pb_va_init_with_ops(&ctx, 1, &ops) == VA_STATUS_SUCCESS);
    drv = (struct pb_va_driver *)ctx.pDriverData;

    /* libva2 va_CheckVtable requires positive max_* and all VA 1.0 + 1.1 pointers non-NULL. */
    CHECK(ctx.max_profiles > 0 && ctx.max_entrypoints > 0 && ctx.max_attributes > 0);
    CHECK(ctx.max_image_formats > 0 && ctx.max_subpic_formats > 0 &&
          ctx.max_display_attributes > 0);
    CHECK(vt.vaTerminate && vt.vaQueryConfigProfiles && vt.vaQueryConfigEntrypoints);
    CHECK(vt.vaGetConfigAttributes && vt.vaCreateConfig && vt.vaDestroyConfig);
    CHECK(vt.vaQueryConfigAttributes && vt.vaCreateSurfaces && vt.vaDestroySurfaces);
    CHECK(vt.vaCreateContext && vt.vaDestroyContext && vt.vaCreateBuffer);
    CHECK(vt.vaBufferSetNumElements && vt.vaMapBuffer && vt.vaUnmapBuffer && vt.vaDestroyBuffer);
    CHECK(vt.vaBeginPicture && vt.vaRenderPicture && vt.vaEndPicture);
    CHECK(vt.vaSyncSurface && vt.vaQuerySurfaceStatus && vt.vaPutSurface);
    CHECK(vt.vaQueryImageFormats && vt.vaCreateImage && vt.vaDeriveImage && vt.vaDestroyImage);
    CHECK(vt.vaSetImagePalette && vt.vaGetImage && vt.vaPutImage);
    CHECK(vt.vaQuerySubpictureFormats && vt.vaCreateSubpicture && vt.vaDestroySubpicture);
    CHECK(vt.vaSetSubpictureImage && vt.vaSetSubpictureChromakey && vt.vaSetSubpictureGlobalAlpha);
    CHECK(vt.vaAssociateSubpicture && vt.vaDeassociateSubpicture);
    CHECK(vt.vaQueryDisplayAttributes && vt.vaGetDisplayAttributes && vt.vaSetDisplayAttributes);
    CHECK(vt.vaBufferInfo && vt.vaCreateSurfaces2 && vt.vaQuerySurfaceAttributes &&
          vt.vaExportSurfaceHandle);

    /* Unimplemented legacy subpicture/palette/display-attr stubs return UNIMPLEMENTED & count. */
    CHECK(vt.vaSetImagePalette(&ctx, 0, NULL) == VA_STATUS_ERROR_UNIMPLEMENTED);
    CHECK(vt.vaCreateSubpicture(&ctx, 0, &subpic) == VA_STATUS_ERROR_UNIMPLEMENTED);
    CHECK(vt.vaDestroySubpicture(&ctx, 0) == VA_STATUS_ERROR_UNIMPLEMENTED);
    CHECK(vt.vaSetSubpictureImage(&ctx, 0, 0) == VA_STATUS_ERROR_UNIMPLEMENTED);
    CHECK(vt.vaSetSubpictureChromakey(&ctx, 0, 0, 0, 0) == VA_STATUS_ERROR_UNIMPLEMENTED);
    CHECK(vt.vaSetSubpictureGlobalAlpha(&ctx, 0, 1.0f) == VA_STATUS_ERROR_UNIMPLEMENTED);
    CHECK(vt.vaAssociateSubpicture(&ctx, 0, NULL, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0) ==
          VA_STATUS_ERROR_UNIMPLEMENTED);
    CHECK(vt.vaDeassociateSubpicture(&ctx, 0, NULL, 0) == VA_STATUS_ERROR_UNIMPLEMENTED);
    CHECK(vt.vaGetDisplayAttributes(&ctx, &dattr, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
    CHECK(vt.vaSetDisplayAttributes(&ctx, &dattr, 1) == VA_STATUS_ERROR_UNIMPLEMENTED);
    CHECK(drv->counters.refused_op == 10u);

    /* vaBufferInfo reports created buffer metadata; vaDeriveImage/vaGetImage sync submitted. */
    CHECK(vt.vaCreateBuffer(&ctx, VA_INVALID_ID, VASliceDataBufferType, 32u, 2u, NULL, &buf) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaBufferInfo(&ctx, buf, &btype, &bsize, &bnum) == VA_STATUS_SUCCESS);
    CHECK(btype == VASliceDataBufferType && bsize == 32u && bnum == 2u);
    CHECK(vt.vaCreateSurfaces(&ctx, 64, 64, VA_RT_FORMAT_YUV420, 1, &surf) == VA_STATUS_SUCCESS);
    pb_va_lookup_surface(drv, surf)->submitted = true;
    CHECK(vt.vaDeriveImage(&ctx, surf, &img) == VA_STATUS_SUCCESS);
    CHECK(!pb_va_lookup_surface(drv, surf)->submitted);
    CHECK(vt.vaDestroyImage(&ctx, img.image_id) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateImage(&ctx, &fmt, 64, 64, &img) == VA_STATUS_SUCCESS);
    pb_va_lookup_surface(drv, surf)->submitted = true;
    CHECK(vt.vaGetImage(&ctx, surf, 0, 0, 64, 64, img.image_id) == VA_STATUS_SUCCESS);
    CHECK(!pb_va_lookup_surface(drv, surf)->submitted);

    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

struct mt_va_args {
    struct VADriverContext *ctx;
    struct VADriverVTable *vt;
    VAContextID vactx;
    VASurfaceID surfs[4];
    int tid;
    int errors;
};

static void *mt_decoder_thread(void *arg)
{
    struct mt_va_args *a = (struct mt_va_args *)arg;
    VAPictureParameterBufferH264 pic;
    VASliceParameterBufferH264 sp;
    uint8_t bs[64];
    unsigned i;
    memset(&pic, 0, sizeof(pic));
    pic.picture_width_in_mbs_minus1 = 3;
    pic.picture_height_in_mbs_minus1 = 3;
    pic.seq_fields.bits.chroma_format_idc = 1;
    pic.seq_fields.bits.frame_mbs_only_flag = 1;
    for (i = 0; i < 16u; ++i) {
        pic.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
        pic.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    memset(&sp, 0, sizeof(sp));
    sp.slice_data_size = 32u;
    sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    sp.slice_type = 2u; /* I */
    memset(bs, 0x55, sizeof(bs));

    for (i = 0; i < 100u; ++i) {
        VABufferID pic_b = VA_INVALID_ID, sp_b = VA_INVALID_ID, sd_b = VA_INVALID_ID;
        VASurfaceID dst = a->surfs[(i + (unsigned)a->tid) & 3u];
        VABufferID bufs[3];
        pic.CurrPic.picture_id = dst;
        if (a->vt->vaCreateBuffer(a->ctx, a->vactx, VAPictureParameterBufferType, sizeof(pic), 1,
                                  &pic, &pic_b) != VA_STATUS_SUCCESS ||
            a->vt->vaCreateBuffer(a->ctx, a->vactx, VASliceParameterBufferType, sizeof(sp), 1, &sp,
                                  &sp_b) != VA_STATUS_SUCCESS ||
            a->vt->vaCreateBuffer(a->ctx, a->vactx, VASliceDataBufferType, sizeof(bs), 1, bs,
                                  &sd_b) != VA_STATUS_SUCCESS) {
            ++a->errors;
            break;
        }
        bufs[0] = pic_b;
        bufs[1] = sp_b;
        bufs[2] = sd_b;
        if (a->vt->vaBeginPicture(a->ctx, a->vactx, dst) != VA_STATUS_SUCCESS ||
            a->vt->vaRenderPicture(a->ctx, a->vactx, bufs, 3) != VA_STATUS_SUCCESS ||
            a->vt->vaEndPicture(a->ctx, a->vactx) != VA_STATUS_SUCCESS) {
            ++a->errors;
        }
        if (a->vt->vaDestroyBuffer(a->ctx, pic_b) != VA_STATUS_SUCCESS ||
            a->vt->vaDestroyBuffer(a->ctx, sp_b) != VA_STATUS_SUCCESS ||
            a->vt->vaDestroyBuffer(a->ctx, sd_b) != VA_STATUS_SUCCESS) {
            ++a->errors;
        }
    }
    return NULL;
}

static void *mt_reader_thread(void *arg)
{
    struct mt_va_args *a = (struct mt_va_args *)arg;
    unsigned i;
    for (i = 0; i < 100u; ++i) {
        VASurfaceID s = a->surfs[(i + (unsigned)a->tid) & 3u];
        VAImage img;
        void *p = NULL;
        if (a->vt->vaDeriveImage(a->ctx, s, &img) != VA_STATUS_SUCCESS ||
            a->vt->vaMapBuffer(a->ctx, img.buf, &p) != VA_STATUS_SUCCESS || !p ||
            a->vt->vaUnmapBuffer(a->ctx, img.buf) != VA_STATUS_SUCCESS ||
            a->vt->vaDestroyImage(a->ctx, img.image_id) != VA_STATUS_SUCCESS ||
            a->vt->vaSyncSurface(a->ctx, s) != VA_STATUS_SUCCESS) {
            ++a->errors;
        }
    }
    return NULL;
}

static void test_multithread_va_safety(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VAConfigAttrib cattr = {VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420};
    VAConfigID cfg = VA_INVALID_ID;
    VAContextID vactx = VA_INVALID_ID;
    VASurfaceID surfs[4] = {VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE,
                            VA_INVALID_SURFACE};
    struct mt_va_args args[4];
    pthread_t th[4];
    unsigned k;

    memset(&hw, 0, sizeof(hw));
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_H264;
    hw.next_va = UINT32_C(0x60000000);
    ops = make_ops(&hw);

    CHECK(pb_va_init_with_ops(&ctx, 7, &ops) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateConfig(&ctx, VAProfileH264ConstrainedBaseline, VAEntrypointVLD, &cattr, 1,
                            &cfg) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateSurfaces(&ctx, 64, 64, VA_RT_FORMAT_YUV420, 4, surfs) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, cfg, 80, 64, VA_PROGRESSIVE, surfs, 4, &vactx) ==
          VA_STATUS_SUCCESS);

    for (k = 0; k < 4u; ++k) {
        args[k].ctx = &ctx;
        args[k].vt = &vt;
        args[k].vactx = vactx;
        memcpy(args[k].surfs, surfs, sizeof(surfs));
        args[k].tid = (int)k;
        args[k].errors = 0;
        CHECK(pthread_create(&th[k], NULL, k < 2u ? mt_decoder_thread : mt_reader_thread,
                             &args[k]) == 0);
    }
    for (k = 0; k < 4u; ++k) {
        CHECK(pthread_join(th[k], NULL) == 0);
        CHECK(args[k].errors == 0);
    }
    CHECK(hw.submit_count == 200u);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* Copy-back from threads, as a player's decoder, presenter and downloader do: derived read
 * maps, vaGetImage and surfaces destroyed while their images live, with the reads running
 * outside the driver's lock. Each copy must show its surface's bytes; no call may fail. */
struct copyback_args {
    struct VADriverContext *ctx;
    struct VADriverVTable *vt;
    VASurfaceID surfs[2];
    uint32_t chroma;
    int tid;
    int errors;
};

static void *copyback_thread(void *arg)
{
    struct copyback_args *a = (struct copyback_args *)arg;
    VAImageFormat fmt;
    unsigned i;
    memset(&fmt, 0, sizeof(fmt));
    fmt.fourcc = VA_FOURCC_NV12;
    for (i = 0; i < 150u; ++i) {
        const unsigned k = (i + (unsigned)a->tid) & 1u;
        const uint8_t want = (uint8_t)(0x40u + k);
        VAImage img;
        uint8_t *p = NULL;
        VASurfaceID own = VA_INVALID_SURFACE;
        if (a->tid == 0 || a->tid == 1) { /* GStreamer: derive, read-only map, destroy */
            if (a->vt->vaDeriveImage(a->ctx, a->surfs[k], &img) != VA_STATUS_SUCCESS) {
                ++a->errors;
                continue;
            }
#if VA_CHECK_VERSION(1, 21, 0)
            if (a->vt->vaMapBuffer2(a->ctx, img.buf, (void **)&p, VA_MAPBUFFER_FLAG_READ) !=
#else
            if (a->vt->vaMapBuffer(a->ctx, img.buf, (void **)&p) !=
#endif
                    VA_STATUS_SUCCESS ||
                !p || p[0] != want || p[a->chroma] != want)
                ++a->errors;
            if (a->vt->vaUnmapBuffer(a->ctx, img.buf) != VA_STATUS_SUCCESS ||
                a->vt->vaDestroyImage(a->ctx, img.image_id) != VA_STATUS_SUCCESS)
                ++a->errors;
        } else if (a->tid == 2) { /* FFmpeg: create, vaGetImage, map, destroy */
            if (a->vt->vaCreateImage(a->ctx, &fmt, 320, 240, &img) != VA_STATUS_SUCCESS ||
                a->vt->vaGetImage(a->ctx, a->surfs[k], 0, 0, 320, 240, img.image_id) !=
                    VA_STATUS_SUCCESS ||
                a->vt->vaMapBuffer(a->ctx, img.buf, (void **)&p) != VA_STATUS_SUCCESS || !p ||
                p[0] != want || p[img.offsets[1]] != want ||
                a->vt->vaUnmapBuffer(a->ctx, img.buf) != VA_STATUS_SUCCESS ||
                a->vt->vaDestroyImage(a->ctx, img.image_id) != VA_STATUS_SUCCESS)
                ++a->errors;
        } else { /* a surface of its own, destroyed before its derived image */
            if (a->vt->vaCreateSurfaces(a->ctx, 320, 240, VA_RT_FORMAT_YUV420, 1, &own) !=
                    VA_STATUS_SUCCESS ||
                a->vt->vaDeriveImage(a->ctx, own, &img) != VA_STATUS_SUCCESS) {
                ++a->errors;
                continue;
            }
#if VA_CHECK_VERSION(1, 21, 0)
            if (a->vt->vaMapBuffer2(a->ctx, img.buf, (void **)&p, VA_MAPBUFFER_FLAG_READ) !=
                VA_STATUS_SUCCESS)
                ++a->errors;
#endif
            if (a->vt->vaDestroySurfaces(a->ctx, &own, 1) != VA_STATUS_SUCCESS ||
                a->vt->vaDestroyImage(a->ctx, img.image_id) != VA_STATUS_SUCCESS)
                ++a->errors;
        }
    }
    return NULL;
}

static void test_copyback_threads(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    struct pb_va_driver *drv;
    struct copyback_args args[4];
    pthread_t th[4];
    unsigned k;

    memset(&hw, 0, sizeof(hw));
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u; /* GMA 500: read-only maps take a snapshot */
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_H264;
    ops = make_ops(&hw);
    CHECK(pb_va_init_with_ops(&ctx, 7, &ops) == VA_STATUS_SUCCESS);
    drv = (struct pb_va_driver *)ctx.pDriverData;
    CHECK(vt.vaCreateSurfaces(&ctx, 320, 240, VA_RT_FORMAT_YUV420, 2, args[0].surfs) ==
          VA_STATUS_SUCCESS);
    for (k = 0; k < 2u; ++k) {
        struct pb_va_surface *s = pb_va_lookup_surface(drv, args[0].surfs[k]);
        memset(s->bo.cpu, 0x40 + (int)k, s->bo.size);
        args[0].chroma = s->chroma_offset;
    }
    for (k = 0; k < 4u; ++k) {
        args[k].ctx = &ctx;
        args[k].vt = &vt;
        memcpy(args[k].surfs, args[0].surfs, sizeof(args[0].surfs));
        args[k].chroma = args[0].chroma;
        args[k].tid = (int)k;
        args[k].errors = 0;
        CHECK(pthread_create(&th[k], NULL, copyback_thread, &args[k]) == 0);
    }
    for (k = 0; k < 4u; ++k) {
        CHECK(pthread_join(th[k], NULL) == 0);
        CHECK(args[k].errors == 0);
    }
    CHECK(drv->pending_buffers == 0u);
    CHECK(vt.vaDestroySurfaces(&ctx, args[0].surfs, 2) == VA_STATUS_SUCCESS);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u);
}

static void test_zero_alloc_ring_staging(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VAConfigAttrib cattr = {VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420};
    VAConfigID cfg = VA_INVALID_ID;
    VAContextID vactx = VA_INVALID_ID;
    VASurfaceID surf = VA_INVALID_SURFACE;
    VAPictureParameterBufferMPEG2 pic;
    uint32_t frame, s, handles_after_warmup = 0u;
    uint8_t *big_bs;

    memset(&hw, 0, sizeof(hw));
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_MPEG2;
    hw.next_va = UINT32_C(0x70000000);
    ops = make_ops(&hw);

    CHECK(pb_va_init_with_ops(&ctx, 7, &ops) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateConfig(&ctx, VAProfileMPEG2Main, VAEntrypointVLD, &cattr, 1, &cfg) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateSurfaces(&ctx, 1920, 1080, VA_RT_FORMAT_YUV420, 1, &surf) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, cfg, 1920, 1080, VA_PROGRESSIVE, &surf, 1, &vactx) ==
          VA_STATUS_SUCCESS);

    memset(&pic, 0, sizeof(pic));
    pic.horizontal_size = 1920;
    pic.vertical_size = 1080;
    pic.picture_coding_type = 1;
    pic.picture_coding_extension.bits.picture_structure = 3;
    pic.picture_coding_extension.bits.progressive_frame = 1;
    pic.picture_coding_extension.bits.is_first_field = 1;

    /* 16 consecutive 68-slice 1080p MPEG-2 frames: after 8-slot ring warmup, 0 BO allocs! */
    for (frame = 0; frame < 16u; ++frame) {
        VABufferID pic_b = VA_INVALID_ID;
        VABufferID sp_b[68], sd_b[68];
        uint8_t slice_data[256];
        memset(slice_data, (int)(frame + 1u), sizeof(slice_data));
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                                &pic_b) == VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vactx, surf) == VA_STATUS_SUCCESS);
        CHECK(vt.vaRenderPicture(&ctx, vactx, &pic_b, 1) == VA_STATUS_SUCCESS);
        for (s = 0; s < 68u; ++s) {
            VASliceParameterBufferMPEG2 sp;
            VABufferID pair[2];
            memset(&sp, 0, sizeof(sp));
            sp.slice_data_size = sizeof(slice_data);
            sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
            sp.slice_vertical_position = s;
            sp.quantiser_scale_code = 4;
            CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceParameterBufferType, sizeof(sp), 1, &sp,
                                    &sp_b[s]) == VA_STATUS_SUCCESS);
            CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, sizeof(slice_data), 1,
                                    slice_data, &sd_b[s]) == VA_STATUS_SUCCESS);
            pair[0] = sp_b[s];
            pair[1] = sd_b[s];
            CHECK(vt.vaRenderPicture(&ctx, vactx, pair, 2) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
        CHECK(hw.last_submit.msg_count == 68u);
        CHECK(hw.last_submit.bo_count <= 5u);
        CHECK(vt.vaDestroyBuffer(&ctx, pic_b) == VA_STATUS_SUCCESS);
        for (s = 0; s < 68u; ++s) {
            CHECK(vt.vaDestroyBuffer(&ctx, sp_b[s]) == VA_STATUS_SUCCESS);
            CHECK(vt.vaDestroyBuffer(&ctx, sd_b[s]) == VA_STATUS_SUCCESS);
        }
        if (frame == PB_VA_CMDBUF_RING_LEN - 1u)
            handles_after_warmup = hw.next_handle;
    }
    CHECK(hw.next_handle == handles_after_warmup);
    /* 68 slices outgrow the 4 KiB start: the command BO doubled, short of the maximum. */
    CHECK(((struct pb_va_driver *)ctx.pDriverData)->counters.cmdbuf_grows > 0u);
    CHECK(hw.last_cmd_size > PB_VA_CMDBUF_MIN_BYTES && hw.last_cmd_size < PB_VA_CMDBUF_MAX_BYTES);
    CHECK(((struct pb_va_driver *)ctx.pDriverData)->counters.refused_op == 0u);

    /* Oversized >256 KiB slice triggers lazy bs_ring growth cleanly with zero BO leaks. */
    big_bs = (uint8_t *)calloc(1u, 300000u);
    CHECK(big_bs != NULL);
    {
        VABufferID pic_b = VA_INVALID_ID, sp_b = VA_INVALID_ID, sd_b = VA_INVALID_ID;
        VASliceParameterBufferMPEG2 sp;
        VABufferID bufs[3];
        memset(&sp, 0, sizeof(sp));
        sp.slice_data_size = 300000u;
        sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
        sp.quantiser_scale_code = 4;
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                                &pic_b) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceParameterBufferType, sizeof(sp), 1, &sp,
                                &sp_b) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, 300000u, 1, big_bs, &sd_b) ==
              VA_STATUS_SUCCESS);
        bufs[0] = pic_b;
        bufs[1] = sp_b;
        bufs[2] = sd_b;
        CHECK(vt.vaBeginPicture(&ctx, vactx, surf) == VA_STATUS_SUCCESS);
        CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 3) == VA_STATUS_SUCCESS);
        CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
        CHECK(hw.next_handle == handles_after_warmup + 1u);
    }
    free(big_bs);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* One 720p H.264 P picture into TARGET from REF (ReferenceFrames[0] and RefPicList0[0]). */
struct h264_ref_case {
    VAPictureParameterBufferH264 pic;
    VASliceParameterBufferH264 sp;
    const VAIQMatrixBufferH264 *iq; /* NULL: the client sends none */
};

static void h264_ref_case_init(struct h264_ref_case *k, VASurfaceID target, VASurfaceID ref)
{
    uint32_t i;
    memset(k, 0, sizeof(*k));
    k->pic.CurrPic.picture_id = target;
    k->pic.CurrPic.TopFieldOrderCnt = 2;
    k->pic.CurrPic.BottomFieldOrderCnt = 2;
    k->pic.CurrPic.flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
    for (i = 0; i < 16u; ++i) {
        k->pic.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
        k->pic.ReferenceFrames[i].flags = VA_PICTURE_H264_INVALID;
    }
    k->pic.ReferenceFrames[0].picture_id = ref;
    k->pic.ReferenceFrames[0].flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
    k->pic.picture_width_in_mbs_minus1 = 79;  /* 1280 / 16 - 1 */
    k->pic.picture_height_in_mbs_minus1 = 44; /* 720 / 16 - 1 */
    k->pic.num_ref_frames = 1;
    k->pic.seq_fields.bits.chroma_format_idc = 1;
    k->pic.seq_fields.bits.frame_mbs_only_flag = 1;
    k->pic.pic_fields.bits.entropy_coding_mode_flag = 1;
    k->sp.slice_data_size = 64u;
    k->sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    k->sp.slice_data_bit_offset = 24u;
    k->sp.slice_type = 0u; /* P */
    for (i = 0; i < 32u; ++i) {
        k->sp.RefPicList0[i].picture_id = VA_INVALID_SURFACE;
        k->sp.RefPicList0[i].flags = VA_PICTURE_H264_INVALID;
        k->sp.RefPicList1[i].picture_id = VA_INVALID_SURFACE;
        k->sp.RefPicList1[i].flags = VA_PICTURE_H264_INVALID;
    }
    k->sp.RefPicList0[0] = k->pic.ReferenceFrames[0];
}

static VAStatus h264_ref_case_decode(struct VADriverContext *ctx, struct VADriverVTable *vt,
                                     VAContextID vactx, const struct h264_ref_case *k)
{
    uint8_t bs[128];
    VABufferID bufs[4];
    const int count = k->iq ? 4 : 3;
    VAStatus st;
    memset(bs, 0xaa, sizeof(bs));
    CHECK(vt->vaCreateBuffer(ctx, vactx, VAPictureParameterBufferType, sizeof(k->pic), 1,
                             (void *)&k->pic, &bufs[0]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateBuffer(ctx, vactx, VASliceParameterBufferType, sizeof(k->sp), 1,
                             (void *)&k->sp, &bufs[1]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateBuffer(ctx, vactx, VASliceDataBufferType, sizeof(bs), 1, bs, &bufs[2]) ==
          VA_STATUS_SUCCESS);
    if (k->iq)
        CHECK(vt->vaCreateBuffer(ctx, vactx, VAIQMatrixBufferType, sizeof(*k->iq), 1, (void *)k->iq,
                                 &bufs[3]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaBeginPicture(ctx, vactx, k->pic.CurrPic.picture_id) == VA_STATUS_SUCCESS);
    CHECK(vt->vaRenderPicture(ctx, vactx, bufs, count) == VA_STATUS_SUCCESS);
    st = vt->vaEndPicture(ctx, vactx);
    for (int i = 0; i < count; ++i)
        CHECK(vt->vaDestroyBuffer(ctx, bufs[i]) == VA_STATUS_SUCCESS);
    return st;
}

static void h264_ref_case_open(struct mock_hw *hw, struct VADriverContext *ctx,
                               struct VADriverVTable *vt, VAConfigID *cfg)
{
    struct pb_va_ops ops;
    VAConfigAttrib cattr = {VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420};
    memset(hw, 0, sizeof(*hw));
    memset(ctx, 0, sizeof(*ctx));
    memset(vt, 0, sizeof(*vt));
    ctx->vtable = vt;
    hw->info.present = true;
    hw->info.fw_ready = true;
    hw->info.chip_id = 0x8108u;
    hw->info.stride_mask = POULSBO_STRIDES;
    hw->info.codec_caps = PB_VA_CAP_H264;
    hw->next_va = UINT32_C(0x60000000);
    ops = make_ops(hw);
    CHECK(pb_va_init_with_ops(ctx, 7, &ops) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateConfig(ctx, VAProfileH264High, VAEntrypointVLD, &cattr, 1, cfg) ==
          VA_STATUS_SUCCESS);
}

/* Field and MBAFF pictures that start their slice anywhere in the picture pass the kernel's
 * validator (mock_submit runs it): a 720-line picture coded in 46 macroblock rows and
 * the largest one. */
static void test_h264_field_and_mbaff_slices(void)
{
    static const struct {
        uint32_t mb_w, mb_h;
        bool field, bottom;
        uint32_t first, first_mb, last_mb; /* first_mb_in_slice; the render message's */
    } cases[] = {
        {80u, 46u, true, false, 0u, 0x0000u, 0x164fu},
        {80u, 46u, true, true, 80u * 22u + 79u, 0x164fu, 0x164fu},
        {80u, 46u, false, false, 0u, 0x0000u, 0x2d4fu},
        {80u, 46u, false, false, 80u * 22u + 3u, 0x2c03u, 0x2d4fu}, /* the last row of pairs */
        {120u, 68u, true, true, 120u * 33u + 119u, 0x2177u, 0x2177u},
        {120u, 68u, false, false, 120u * 33u + 119u, 0x4277u, 0x4377u},
    };
    struct mock_hw hw;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VAConfigID cfg = VA_INVALID_ID;
    uint32_t i;

    h264_ref_case_open(&hw, &ctx, &vt, &cfg);
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const uint32_t frames = hw.submit_count;
        const uint32_t w = cases[i].mb_w * 16u, h = cases[i].mb_h * 16u - 8u;
        VASurfaceID s[2];
        VAContextID vactx = VA_INVALID_ID;
        struct h264_ref_case k;
        CHECK(vt.vaCreateSurfaces(&ctx, (int)w, (int)h, VA_RT_FORMAT_YUV420, 2, s) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateContext(&ctx, cfg, (int)w, (int)h, VA_PROGRESSIVE, s, 2, &vactx) ==
              VA_STATUS_SUCCESS);
        h264_ref_case_init(&k, s[1], s[0]);
        k.pic.picture_width_in_mbs_minus1 = (uint16_t)(cases[i].mb_w - 1u);
        k.pic.picture_height_in_mbs_minus1 = (uint16_t)(cases[i].mb_h - 1u);
        k.pic.seq_fields.bits.frame_mbs_only_flag = 0;
        k.pic.seq_fields.bits.mb_adaptive_frame_field_flag = 1;
        k.pic.pic_fields.bits.field_pic_flag = cases[i].field;
        if (cases[i].field)
            k.pic.CurrPic.flags |=
                cases[i].bottom ? VA_PICTURE_H264_BOTTOM_FIELD : VA_PICTURE_H264_TOP_FIELD;
        k.sp.first_mb_in_slice = (uint16_t)cases[i].first;
        CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
        CHECK(hw.submit_count == frames + 1u);
        CHECK(hw.log_first_mb[frames % 8u] == cases[i].first_mb);
        CHECK(rd32(hw.last_cmdbuf + hw.last_submit.msg_offset + 24u) >> 16 == cases[i].last_mb);
        CHECK(!(hw.log_first_flags[frames % 8u] & MSVDX_RENDER_FLAG_H264_MBAFF) == cases[i].field);
        CHECK(vt.vaDestroyContext(&ctx, vactx) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroySurfaces(&ctx, s, 2) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* A reference that names a destroyed surface, or a live surface outside the picture's DPB, is
 * refused before submission and counted on the context; an active list entry that names no
 * picture (FFmpeg's missing reference) is decoded and counted. */
static void test_h264_unknown_reference(void)
{
    struct mock_hw hw;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VAConfigID cfg = VA_INVALID_ID;
    VASurfaceID s[4];
    VAContextID vactx = VA_INVALID_ID;
    struct h264_ref_case k;
    struct pb_va_driver *drv;
    struct pb_va_context *c;
    uint32_t submits, refused;

    h264_ref_case_open(&hw, &ctx, &vt, &cfg);
    drv = (struct pb_va_driver *)ctx.pDriverData;
    CHECK(vt.vaCreateSurfaces(&ctx, 1280, 720, VA_RT_FORMAT_YUV420, 4, s) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, cfg, 1280, 720, VA_PROGRESSIVE, s, 4, &vactx) ==
          VA_STATUS_SUCCESS);
    c = (struct pb_va_context *)PB_VA_LOOKUP(drv, contexts, PB_VA_ID_TAG_CONTEXT, vactx);
    CHECK(c != NULL);

    h264_ref_case_init(&k, s[1], s[0]);
    CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
    CHECK(hw.submit_count == 1u && c->unknown_refs == 0u && c->missing_refs == 0u);

    /* The reference is destroyed while the stream still names it. */
    CHECK(vt.vaDestroySurfaces(&ctx, &s[0], 1) == VA_STATUS_SUCCESS);
    submits = hw.submit_count;
    refused = drv->counters.refused_op;
    CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(hw.submit_count == submits && c->unknown_refs == 1u);
    CHECK(drv->counters.refused_op == refused + 1u);
    CHECK(c->ref_log_ns != 0u);

    /* A list entry naming a live surface that is not in the DPB. */
    h264_ref_case_init(&k, s[2], s[1]);
    k.sp.RefPicList0[0].picture_id = s[3];
    CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(hw.submit_count == submits && c->unknown_refs == 2u);

    /* The current picture itself, not in the DPB; a second field's frame is there. */
    h264_ref_case_init(&k, s[2], s[1]);
    k.sp.RefPicList0[0].picture_id = s[2];
    CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(hw.submit_count == submits && c->unknown_refs == 3u);

    /* A reference of another layout (a surface of a smaller pool: another stride): the picture
     * programs the target's pitch for it, so it is refused as VC-1, MPEG-2 and MPEG-4 refuse it. */
    {
        VASurfaceID small;
        CHECK(vt.vaCreateSurfaces(&ctx, 320, 240, VA_RT_FORMAT_YUV420, 1, &small) ==
              VA_STATUS_SUCCESS);
        CHECK(pb_va_lookup_surface(drv, small)->stride != pb_va_lookup_surface(drv, s[2])->stride);
        h264_ref_case_init(&k, s[2], small);
        CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_ERROR_INVALID_SURFACE);
        CHECK(hw.submit_count == submits && c->unknown_refs == 4u);
        CHECK(vt.vaDestroySurfaces(&ctx, &small, 1) == VA_STATUS_SUCCESS);
    }

    /* List 1 of a B slice is held to the same rule, past its first entry too. */
    h264_ref_case_init(&k, s[2], s[1]);
    k.sp.slice_type = 1u;
    k.sp.num_ref_idx_l1_active_minus1 = 1u;
    k.sp.RefPicList1[0] = k.sp.RefPicList0[0];
    k.sp.RefPicList1[1] = k.sp.RefPicList0[0];
    k.sp.RefPicList1[1].picture_id = s[3];
    CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(hw.submit_count == submits && c->unknown_refs == 5u);

    /* The context still decodes after a refusal. */
    h264_ref_case_init(&k, s[2], s[1]);
    CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
    CHECK(hw.submit_count == submits + 1u);

    /* A bottom field that reads the top field of its own frame, listed in the DPB. */
    h264_ref_case_init(&k, s[2], s[2]);
    k.pic.seq_fields.bits.frame_mbs_only_flag = 0;
    k.pic.picture_height_in_mbs_minus1 = 45;
    k.pic.pic_fields.bits.field_pic_flag = 1;
    k.pic.CurrPic.flags |= VA_PICTURE_H264_BOTTOM_FIELD;
    CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
    submits = hw.submit_count - 1u;
    h264_ref_case_init(&k, s[2], s[1]);

    /* A missing reference (no picture) keeps decoding and is counted. */
    k.sp.num_ref_idx_l0_active_minus1 = 1u;
    CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
    CHECK(hw.submit_count == submits + 2u && c->missing_refs == 1u && c->unknown_refs == 5u);

    /* The context's counts reach the driver totals the trace prints. */
    CHECK(vt.vaDestroyContext(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(drv->counters.unknown_refs == 5u && drv->counters.missing_refs == 1u);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* The engine keeps the last scaling lists it was sent, so each picture sends its own: a High one the
 * client's, or flat ones where the client sends none, and a Main or Constrained Baseline one flat
 * ones whatever the client sends. */
static void test_h264_scaling_lists(void)
{
    static const VAProfile profiles[3] = {VAProfileH264High, VAProfileH264Main,
                                          VAProfileH264ConstrainedBaseline};
    struct mock_hw hw;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VAConfigAttrib cattr = {VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420};
    VAConfigID cfg = VA_INVALID_ID;
    VASurfaceID s[2];
    VAIQMatrixBufferH264 iq;
    struct h264_ref_case k;
    uint8_t own[2u * 64u + 6u * 16u], flat[sizeof(own)];
    uint32_t p;

    /* The order in the matrix RAM: 8x8 inter and intra, then the 4x4 lists 0, 3, 4, 1, 5 and 2. */
    static const uint8_t order[6] = {0u, 3u, 4u, 1u, 5u, 2u};
    memset(&iq, 0, sizeof(iq));
    for (uint32_t l = 0; l < 6u; ++l) {
        memset(iq.ScalingList4x4[l], (int)(20u + l), 16u);
        memset(own + 128u + 16u * l, 20 + order[l], 16u);
    }
    memset(iq.ScalingList8x8[0], 30, 64u);
    memset(iq.ScalingList8x8[1], 31, 64u);
    memset(own, 31, 64u);
    memset(own + 64u, 30, 64u);
    memset(flat, 16, sizeof(flat));
    h264_ref_case_open(&hw, &ctx, &vt, &cfg);
    CHECK(vt.vaCreateSurfaces(&ctx, 1280, 720, VA_RT_FORMAT_YUV420, 2, s) == VA_STATUS_SUCCESS);
    for (p = 0; p < 3u; ++p) {
        VAContextID vactx = VA_INVALID_ID;
        CHECK(vt.vaCreateConfig(&ctx, profiles[p], VAEntrypointVLD, &cattr, 1, &cfg) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateContext(&ctx, cfg, 1280, 720, VA_PROGRESSIVE, s, 2, &vactx) ==
              VA_STATUS_SUCCESS);
        h264_ref_case_init(&k, s[1], s[0]);
        k.iq = &iq;
        CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
        CHECK(memcmp(cmd_find(&hw, MSVDX_VEC_IQRAM_OFF), p == 0u ? own : flat, sizeof(own)) == 0);
        k.iq = NULL;
        CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
        CHECK(memcmp(cmd_find(&hw, MSVDX_VEC_IQRAM_OFF), flat, sizeof(flat)) == 0);
        CHECK(vt.vaDestroyContext(&ctx, vactx) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* One frame of the slot test: TARGET at POC, the references newest first as FFmpeg passes
 * ReferenceFrames, list 0 / list 1 with one active entry each. */
static void h264_slot_pic(struct h264_ref_case *k, VASurfaceID target, int32_t poc,
                          uint32_t slice_type, const VASurfaceID *refs, const int32_t *ref_pocs,
                          uint32_t ref_count, VASurfaceID l0, VASurfaceID l1)
{
    h264_ref_case_init(k, target, VA_INVALID_SURFACE);
    k->pic.CurrPic.TopFieldOrderCnt = poc;
    k->pic.CurrPic.BottomFieldOrderCnt = poc;
    k->pic.num_ref_frames = 4;
    k->pic.ReferenceFrames[0].flags = VA_PICTURE_H264_INVALID;
    for (uint32_t i = 0; i < ref_count; ++i) {
        k->pic.ReferenceFrames[i].picture_id = refs[i];
        k->pic.ReferenceFrames[i].flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
        k->pic.ReferenceFrames[i].TopFieldOrderCnt = ref_pocs[i];
        k->pic.ReferenceFrames[i].BottomFieldOrderCnt = ref_pocs[i];
        if (refs[i] == l0)
            k->sp.RefPicList0[0] = k->pic.ReferenceFrames[i];
        if (refs[i] == l1)
            k->sp.RefPicList1[0] = k->pic.ReferenceFrames[i];
    }
    if (l0 == VA_INVALID_SURFACE)
        k->sp.RefPicList0[0].flags = VA_PICTURE_H264_INVALID;
    k->sp.slice_type = (uint8_t)slice_type;
    k->sp.direct_spatial_mv_pred_flag = 0; /* temporal direct */
}

/* MSVDX names references by DPB slot, also in the co-located store a picture leaves for later
 * temporal direct B pictures. FFmpeg puts each new reference first in ReferenceFrames, so a slot
 * taken from that position would move under the store: a surface keeps its slot while referenced
 * and a new reference takes the lowest free slot. */
static void test_h264_stable_dpb_slots(void)
{
    struct mock_hw hw;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VAConfigID cfg = VA_INVALID_ID;
    VASurfaceID s[4];
    VAContextID vactx = VA_INVALID_ID;
    struct h264_ref_case k;
    struct pb_va_driver *drv;
    const uint8_t *p;

    h264_ref_case_open(&hw, &ctx, &vt, &cfg);
    drv = (struct pb_va_driver *)ctx.pDriverData;
    CHECK(vt.vaCreateSurfaces(&ctx, 1280, 720, VA_RT_FORMAT_YUV420, 4, s) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, cfg, 1280, 720, VA_PROGRESSIVE, s, 4, &vactx) ==
          VA_STATUS_SUCCESS);

    /* I (POC 0) into s0; P (POC 4) into s1 from s0: s0 takes slot 0. */
    h264_slot_pic(&k, s[0], 0, 2u, NULL, NULL, 0u, VA_INVALID_SURFACE, VA_INVALID_SURFACE);
    CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
    {
        const VASurfaceID r[1] = {s[0]};
        const int32_t poc[1] = {0};
        h264_slot_pic(&k, s[1], 4, 0u, r, poc, 1u, s[0], VA_INVALID_SURFACE);
        CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
        p = cmd_find(&hw, MSVDX_BE_VEC_REG(MSVDX_VEC_H264_BE_LIST0));
        CHECK((rd32(p) & 0xffu) == 0u);
    }

    /* Temporal direct B (POC 2) into s2 with ReferenceFrames {s1, s0}: s0 stays in slot 0 (the
     * slot P's co-located store names) and s1 takes slot 1. */
    {
        const VASurfaceID r[2] = {s[1], s[0]};
        const int32_t poc[2] = {4, 0};
        h264_slot_pic(&k, s[2], 2, 1u, r, poc, 2u, s[0], s[1]);
        CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
        /* FOC: current, then one top/bottom pair per slot. */
        p = cmd_find(&hw, MSVDX_BE_VEC_REG(MSVDX_VEC_H264_BE_FOC0));
        CHECK(rd32(p) == 2u && rd32(p + 4u) == 2u);
        CHECK(rd32(p + 8u) == 0u && rd32(p + 12u) == 0u);
        CHECK(rd32(p + 16u) == 4u && rd32(p + 20u) == 4u);
        /* Co-located picture, its store, the inverse table (slot -> list 0 index), list 1. */
        p = cmd_find(&hw, MSVDX_BE_VEC_REG(MSVDX_VEC_H264_BE_COL_PIC0));
        CHECK(rd32(p + 4u) == pb_va_lookup_surface(drv, s[1])->colocated_bo.gpu_va);
        CHECK(p[8] == 0u && p[9] == 0xffu);
        CHECK((rd32(p + 40u) & 0xffu) == 1u);
        p = cmd_find(&hw, MSVDX_BE_VEC_REG(MSVDX_VEC_H264_BE_LIST0));
        CHECK((rd32(p) & 0xffu) == 0u);
        p = cmd_find(&hw, MSVDX_BE_CMD_REG(MSVDX_CMDS_REF_PIC_BASES));
        CHECK(rd32(p) == pb_va_lookup_surface(drv, s[0])->bo.gpu_va);
        CHECK(rd32(p + 8u) == pb_va_lookup_surface(drv, s[1])->bo.gpu_va);
    }

    /* P (POC 8) into s3 from s1 alone: s1 keeps slot 1 and slot 0 is free. */
    {
        const VASurfaceID r[1] = {s[1]};
        const int32_t poc[1] = {4};
        h264_slot_pic(&k, s[3], 8, 0u, r, poc, 1u, s[1], VA_INVALID_SURFACE);
        CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
        p = cmd_find(&hw, MSVDX_BE_VEC_REG(MSVDX_VEC_H264_BE_LIST0));
        CHECK((rd32(p) & 0xffu) == 1u);
    }

    /* P (POC 12) into the reused s0 from {s3, s1}: s3 takes the free slot 0, s1 keeps slot 1. */
    {
        const VASurfaceID r[2] = {s[3], s[1]};
        const int32_t poc[2] = {8, 4};
        h264_slot_pic(&k, s[0], 12, 0u, r, poc, 2u, s[3], VA_INVALID_SURFACE);
        k.sp.num_ref_idx_l0_active_minus1 = 1u;
        k.sp.RefPicList0[1] = k.pic.ReferenceFrames[1];
        CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
        p = cmd_find(&hw, MSVDX_BE_VEC_REG(MSVDX_VEC_H264_BE_LIST0));
        CHECK((rd32(p) & 0xffffu) == 0x0100u);
        p = cmd_find(&hw, MSVDX_BE_CMD_REG(MSVDX_CMDS_REF_PIC_BASES));
        CHECK(rd32(p) == pb_va_lookup_surface(drv, s[3])->bo.gpu_va);
        CHECK(rd32(p + 8u) == pb_va_lookup_surface(drv, s[1])->bo.gpu_va);
        /* Long-term flags by slot: s1 long-term sets bit 1 (header word 6 after SPS0). */
        k.pic.ReferenceFrames[1].flags = VA_PICTURE_H264_LONG_TERM_REFERENCE;
        k.sp.RefPicList0[1] = k.pic.ReferenceFrames[1];
        CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
        p = cmd_find(&hw, MSVDX_BE_VEC_REG(MSVDX_VEC_H264_BE_SPS0));
        CHECK(rd32(p + 24u) == 2u);
    }

    /* A refused picture ({s2, a destroyed surface}) leaves the map as it was: s1 keeps slot 1. */
    {
        VASurfaceID dead;
        const VASurfaceID r[2] = {s[2], VA_INVALID_SURFACE};
        const int32_t poc[2] = {2, 6};
        CHECK(vt.vaCreateSurfaces(&ctx, 1280, 720, VA_RT_FORMAT_YUV420, 1, &dead) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroySurfaces(&ctx, &dead, 1) == VA_STATUS_SUCCESS);
        h264_slot_pic(&k, s[3], 16, 0u, r, poc, 2u, s[2], VA_INVALID_SURFACE);
        k.pic.ReferenceFrames[1].picture_id = dead;
        CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_ERROR_INVALID_SURFACE);
    }
    {
        const VASurfaceID r[1] = {s[1]};
        const int32_t poc[1] = {4};
        h264_slot_pic(&k, s[3], 16, 0u, r, poc, 1u, s[1], VA_INVALID_SURFACE);
        CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
        p = cmd_find(&hw, MSVDX_BE_VEC_REG(MSVDX_VEC_H264_BE_LIST0));
        CHECK((rd32(p) & 0xffu) == 1u);
    }

    /* An IDR with no references frees every slot: the next reference takes slot 0. */
    h264_slot_pic(&k, s[2], 0, 2u, NULL, NULL, 0u, VA_INVALID_SURFACE, VA_INVALID_SURFACE);
    CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
    {
        const VASurfaceID r[1] = {s[2]};
        const int32_t poc[1] = {0};
        h264_slot_pic(&k, s[1], 4, 0u, r, poc, 1u, s[2], VA_INVALID_SURFACE);
        CHECK(h264_ref_case_decode(&ctx, &vt, vactx, &k) == VA_STATUS_SUCCESS);
        p = cmd_find(&hw, MSVDX_BE_VEC_REG(MSVDX_VEC_H264_BE_LIST0));
        CHECK((rd32(p) & 0xffu) == 0u);
    }

    CHECK(vt.vaDestroyContext(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* FFmpeg 7 (libva 2) decodes into a dynamic pool: vaCreateContext gets no render targets and the
 * surfaces are created one at a time afterwards. Such a target and reference decode like surfaces
 * listed at context creation, with their own addresses in the DPB and reconstruction. */
static void test_h264_dynamic_pool(void)
{
    struct mock_hw hw;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VAConfigID cfg = VA_INVALID_ID;
    VASurfaceID listed[2], late[2];
    VAContextID listed_ctx = VA_INVALID_ID, pool_ctx = VA_INVALID_ID;
    struct h264_ref_case k;
    struct pb_va_driver *drv;
    uint32_t listed_size, listed_msgs, i;

    h264_ref_case_open(&hw, &ctx, &vt, &cfg);
    drv = (struct pb_va_driver *)ctx.pDriverData;
    CHECK(vt.vaCreateSurfaces(&ctx, 1280, 720, VA_RT_FORMAT_YUV420, 2, listed) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, cfg, 1280, 720, VA_PROGRESSIVE, listed, 2, &listed_ctx) ==
          VA_STATUS_SUCCESS);
    h264_ref_case_init(&k, listed[1], listed[0]);
    CHECK(h264_ref_case_decode(&ctx, &vt, listed_ctx, &k) == VA_STATUS_SUCCESS);
    listed_size = hw.last_cmd_size;
    listed_msgs = hw.last_submit.msg_count;
    CHECK(vt.vaDestroyContext(&ctx, listed_ctx) == VA_STATUS_SUCCESS);

    CHECK(vt.vaCreateContext(&ctx, cfg, 1280, 720, VA_PROGRESSIVE, NULL, 0, &pool_ctx) ==
          VA_STATUS_SUCCESS);
    for (i = 0; i < 2u; ++i)
        CHECK(vt.vaCreateSurfaces(&ctx, 1280, 720, VA_RT_FORMAT_YUV420, 1, &late[i]) ==
              VA_STATUS_SUCCESS);
    h264_ref_case_init(&k, late[1], late[0]);
    CHECK(h264_ref_case_decode(&ctx, &vt, pool_ctx, &k) == VA_STATUS_SUCCESS);
    CHECK(hw.last_cmd_size == listed_size && hw.last_submit.msg_count == listed_msgs);
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, late[1])->bo.handle, true));
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, late[0])->bo.handle, false));
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, late[1])->colocated_bo.handle, true));
    {
        const struct pb_va_surface *t = pb_va_lookup_surface(drv, late[1]);
        /* The DPB names the late reference, the reconstruction the late target. */
        check_ref_bases(&hw, drv, late, 1u, late[1]);
        CHECK(cmd_reg(&hw, 0x100cu) == t->bo.gpu_va);
        CHECK(cmd_reg(&hw, 0x1010u) == t->bo.gpu_va + t->chroma_offset);
        CHECK(cmd_reg(&hw, 0x0aecu) == t->colocated_bo.gpu_va);
    }
    CHECK(drv->counters.refused_op == 0u && drv->counters.unknown_refs == 0u);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

static void test_mpeg4_end_picture_e2e(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    struct pb_va_driver *drv;
    VAConfigAttrib cattr = {VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420};
    VAConfigID cfg = VA_INVALID_ID;
    VAContextID vactx = VA_INVALID_ID;
    VASurfaceID surfs[3] = {VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE};
    VABufferID pic_b = VA_INVALID_ID, iq_b = VA_INVALID_ID, sp_b = VA_INVALID_ID,
               sd_b = VA_INVALID_ID;
    VAPictureParameterBufferMPEG4 pic;
    VAIQMatrixBufferMPEG4 iq;
    VASliceParameterBufferMPEG4 sp;
    uint8_t bs[128];
    struct msvdx_message msg;

    memset(&hw, 0, sizeof(hw));
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_MPEG4;
    hw.next_va = UINT32_C(0x50000000);
    ops = make_ops(&hw);

    CHECK(pb_va_init_with_ops(&ctx, 7, &ops) == VA_STATUS_SUCCESS);
    drv = (struct pb_va_driver *)ctx.pDriverData;
    CHECK(vt.vaCreateConfig(&ctx, VAProfileMPEG4AdvancedSimple, VAEntrypointVLD, &cattr, 1, &cfg) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateSurfaces(&ctx, 1280, 720, VA_RT_FORMAT_YUV420, 3, surfs) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, cfg, 1280, 720, VA_PROGRESSIVE, surfs, 3, &vactx) ==
          VA_STATUS_SUCCESS);

    memset(&pic, 0, sizeof(pic));
    pic.vop_width = 1280;
    pic.vop_height = 720;
    pic.forward_reference_picture = surfs[0];
    pic.backward_reference_picture = surfs[1];
    pic.vol_fields.bits.quant_type = 1;
    pic.vol_fields.bits.obmc_disable = 1;
    pic.quant_precision = 5;
    pic.vop_fields.bits.vop_coding_type = 2; /* B-VOP */
    pic.vop_fields.bits.backward_reference_vop_coding_type = 1;
    pic.vop_fcode_forward = 1;
    pic.vop_fcode_backward = 1;
    pic.TRB = 1;
    pic.TRD = 2;

    memset(&iq, 0, sizeof(iq));
    iq.load_intra_quant_mat = 1;
    iq.load_non_intra_quant_mat = 1;
    memset(iq.intra_quant_mat, 16, sizeof(iq.intra_quant_mat));
    memset(iq.non_intra_quant_mat, 20, sizeof(iq.non_intra_quant_mat));

    memset(&sp, 0, sizeof(sp));
    sp.slice_data_size = sizeof(bs);
    sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    sp.macroblock_offset = 12;
    sp.quant_scale = 8;
    memset(bs, 0x55, sizeof(bs));

    CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &pic_b) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VAIQMatrixBufferType, sizeof(iq), 1, &iq, &iq_b) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceParameterBufferType, sizeof(sp), 1, &sp, &sp_b) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, sizeof(bs), 1, bs, &sd_b) ==
          VA_STATUS_SUCCESS);

    CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[2]) == VA_STATUS_SUCCESS);
    {
        VABufferID bufs[4] = {pic_b, iq_b, sp_b, sd_b};
        CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 4) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(hw.submit_count == 1u && hw.last_submit.msg_count == 1u);

    CHECK(msvdx_message_decode(hw.last_cmdbuf + hw.last_submit.msg_offset, MSVDX_RENDER_BYTES,
                               MSVDX_HOST_TO_MTX, &msg) == MSVDX_OK);
    CHECK(msg.payload.render.last_mb == 0x2c4fu); /* 720p: (44 << 8) | 79 */
    CHECK(msg.payload.render.operating_mode ==
          msvdx_pack_operating_mode(6u, 2u, MSVDX_CODEC_MODE_MPEG4, 1u, 1u));
    CHECK(msg.payload.render.buffer_size > 0u &&
          msg.payload.render.buffer_size <= MSVDX_CMD_SEG_MAX_BYTES);
    CHECK(rd32(hw.last_cmdbuf + 0u) == MSVDX_CMD_HEADER);
    /* The MPEG-4 FE SAVE/RESTORE LLDMA descriptors target VLR base 0x2000. */
    {
        uint32_t save_va = rd32(hw.last_cmdbuf + 8u);
        uint32_t rest_va = rd32(hw.last_cmdbuf + 12u);
        CHECK(hw.last_cmd_size >= MSVDX_LLDMA_DESC_BYTES);
        CHECK(save_va >= hw.last_cmd_va &&
              save_va - hw.last_cmd_va <= hw.last_cmd_size - MSVDX_LLDMA_DESC_BYTES);
        CHECK(rest_va >= hw.last_cmd_va &&
              rest_va - hw.last_cmd_va <= hw.last_cmd_size - MSVDX_LLDMA_DESC_BYTES);
        CHECK(rd32(hw.last_cmdbuf + (save_va - hw.last_cmd_va) + 8u) == MSVDX_FW_MPEG4_FE_BASE);
        CHECK(rd32(hw.last_cmdbuf + (rest_va - hw.last_cmd_va) + 8u) == MSVDX_FW_MPEG4_FE_BASE);
    }
    /* The address-defaults RENDEC block leads; then the context's VLC set (registers and
     * table), under CONDITIONAL_SKIP SAME_CONTEXT: loaded once until another context's job. */
    CHECK((rd32(hw.last_cmdbuf + 16u) & 0xf0000000u) == MSVDX_CMD_RENDEC_WRITE);
    {
        const uint32_t at = 20u + (rd32(hw.last_cmdbuf + 16u) & 0x000fffffu) * 4u;
        CHECK((rd32(hw.last_cmdbuf + at) & 0xfff00000u) ==
              (MSVDX_CMD_CONDITIONAL_SKIP | (MSVDX_SKIP_SAME_CONTEXT << 20)));
        CHECK((rd32(hw.last_cmdbuf + at + 4u) & 0xf0000000u) == MSVDX_CMD_REGVALPAIR_WRITE);
    }
    check_dma(&hw, cmd_find(&hw, MSVDX_CMD_SLLDMA), pack_context(drv, vactx)->vlc_bo.gpu_va,
              0x3000u, 439u); /* the VLC table, in 16-bit entries */
    CHECK(cmd_reg(&hw, MSVDX_CMD_SR_SETUP) == MSVDX_CMD_SR_SETUP);
    CHECK(cmd_reg(&hw, MSVDX_FE_VEC_REG(MSVDX_VEC_MPEG4_FE_SLICE0)) == 8u << 14); /* its qs */
    /* B-VOP REF_PIC_BASES puts backward ref [0..1] before forward ref [2..3] (DE2.0 order). */
    {
        const VASurfaceID refs[2] = {surfs[1], surfs[0]};
        check_ref_bases(&hw, drv, refs, 2u, surfs[2]);
    }
    /* B-VOP colocated BOs on target & backward ref (surfs[1]). */
    CHECK(pb_va_lookup_surface(drv, surfs[2])->colocated_bo.handle != 0u);
    CHECK(pb_va_lookup_surface(drv, surfs[1])->colocated_bo.handle != 0u);
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, surfs[2])->colocated_bo.handle, true));
    CHECK(has_bo_access(&hw, pb_va_lookup_surface(drv, surfs[1])->colocated_bo.handle, false));

    /* resync_marker_disable == 0 splits embedded ISO/IEC 14496-2 video packet headers cleanly
     * (Simple-profile P-VOP; the interim guard refuses packets in B-VOPs and outside Simple). */
    {
        uint8_t bs2[128];
        VABufferID sd2 = VA_INVALID_ID, pic_p = VA_INVALID_ID, sp_s = VA_INVALID_ID;
        VAConfigID cfg_s = VA_INVALID_ID;
        VAContextID ctx_s = VA_INVALID_ID;
        VAPictureParameterBufferMPEG4 pic_pv = pic;
        struct msvdx_message m0, m1;
        uint32_t refused = drv->counters.refused_mpeg4_packets;
        pic_pv.vop_fields.bits.vop_coding_type = 1; /* P-VOP */
        pic_pv.backward_reference_picture = VA_INVALID_SURFACE;
        memset(bs2, 0x55, sizeof(bs2));
        /* At byte 40: P-VOP resync (fcode 1: 16 zeros + '1'), 12-bit mb_num=80 (0x050), 5-bit
         * qs=5, hec=0: 00000000 00000000 10000010 10000001 010xxxxx -> 00 00 82 81 55. */
        bs2[40] = 0x00u;
        bs2[41] = 0x00u;
        bs2[42] = 0x82u;
        bs2[43] = 0x81u;
        /* The same P-VOP in the Advanced Simple context is refused at its first packet header,
         * so a packetized ASP stream fails at its first VOP, before any submission. */
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic_pv), 1,
                                &pic_pv, &pic_p) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, sizeof(bs2), 1, bs2, &sd2) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[2]) == VA_STATUS_SUCCESS);
        {
            VABufferID bufs[3] = {pic_p, sp_b, sd2};
            CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 3) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_ERROR_DECODING_ERROR);
        CHECK(hw.submit_count == 1u && drv->counters.refused_mpeg4_packets == refused + 1u);

        CHECK(vt.vaCreateConfig(&ctx, VAProfileMPEG4Simple, VAEntrypointVLD, &cattr, 1, &cfg_s) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateContext(&ctx, cfg_s, 1280, 720, VA_PROGRESSIVE, surfs, 3, &ctx_s) ==
              VA_STATUS_SUCCESS);
        pic_p = sd2 = VA_INVALID_ID;
        CHECK(vt.vaCreateBuffer(&ctx, ctx_s, VAPictureParameterBufferType, sizeof(pic_pv), 1,
                                &pic_pv, &pic_p) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, ctx_s, VASliceParameterBufferType, sizeof(sp), 1, &sp,
                                &sp_s) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, ctx_s, VASliceDataBufferType, sizeof(bs2), 1, bs2, &sd2) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, ctx_s, surfs[2]) == VA_STATUS_SUCCESS);
        {
            VABufferID bufs[3] = {pic_p, sp_s, sd2};
            CHECK(vt.vaRenderPicture(&ctx, ctx_s, bufs, 3) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaEndPicture(&ctx, ctx_s) == VA_STATUS_SUCCESS);
        CHECK(hw.submit_count == 2u && hw.last_submit.msg_count == 2u);
        CHECK(drv->counters.refused_mpeg4_packets == refused + 1u);
        CHECK(msvdx_message_decode(hw.last_cmdbuf + hw.last_submit.msg_offset, MSVDX_RENDER_BYTES,
                                   MSVDX_HOST_TO_MTX, &m0) == MSVDX_OK);
        CHECK(msvdx_message_decode(hw.last_cmdbuf + hw.last_submit.msg_offset + MSVDX_RENDER_BYTES,
                                   MSVDX_RENDER_BYTES, MSVDX_HOST_TO_MTX, &m1) == MSVDX_OK);
        CHECK((m0.payload.render.flags & MSVDX_RENDER_FLAG_FIRST_SLICE) != 0u &&
              (m0.payload.render.flags & MSVDX_RENDER_FLAG_NO_RESPONSE) != 0u);
        CHECK((m1.payload.render.flags & MSVDX_RENDER_FLAG_HOST_INT) != 0u);
        /* Slice 1 starts at mb_y=1, mb_x=0, qs=5 -> FE_SLICE0 = (5 << 14) | (1 << 7) = 0x14080. */
        CHECK(cmd_reg(&hw, MSVDX_FE_VEC_REG(MSVDX_VEC_MPEG4_FE_SLICE0)) == 0x14080u);
        /* Slice 0 ends where the header starts. The header's 35 bits end 3 bits into byte 44, where
         * slice 1 starts. */
        const uint32_t bs_va = pack_ring_va(&hw, pack_context(drv, ctx_s)->bs_ring);
        check_bitstream(&hw, cmd_find_in(&hw, MSVDX_CMD_SR_SETUP, 0u), bs_va, 40u, 12u);
        check_bitstream(&hw, cmd_find_in(&hw, MSVDX_CMD_SR_SETUP, 1u), bs_va + 44u,
                        sizeof(bs2) - 44u, 3u);
        /* The scan reads the slice's own bytes at its offset in the client buffer: the same VOP
         * after 128 bytes without a packet header still splits in two. */
        {
            uint8_t bs_off[256];
            VASliceParameterBufferMPEG4 sp_o = sp;
            VABufferID sp_ob = VA_INVALID_ID, sd_o = VA_INVALID_ID;
            memset(bs_off, 0x55, 128u);
            memcpy(bs_off + 128u, bs2, sizeof(bs2));
            sp_o.slice_data_offset = 128u;
            sp_o.slice_data_size = sizeof(bs2);
            CHECK(vt.vaCreateBuffer(&ctx, ctx_s, VASliceParameterBufferType, sizeof(sp_o), 1, &sp_o,
                                    &sp_ob) == VA_STATUS_SUCCESS);
            CHECK(vt.vaCreateBuffer(&ctx, ctx_s, VASliceDataBufferType, sizeof(bs_off), 1, bs_off,
                                    &sd_o) == VA_STATUS_SUCCESS);
            CHECK(vt.vaBeginPicture(&ctx, ctx_s, surfs[2]) == VA_STATUS_SUCCESS);
            {
                VABufferID bufs[3] = {pic_p, sp_ob, sd_o};
                CHECK(vt.vaRenderPicture(&ctx, ctx_s, bufs, 3) == VA_STATUS_SUCCESS);
            }
            CHECK(vt.vaEndPicture(&ctx, ctx_s) == VA_STATUS_SUCCESS);
            CHECK(hw.submit_count == 3u && hw.last_submit.msg_count == 2u);
        }
        /* The same VOP in two fragments (BEGIN, END): the scan cannot see its packets, so it is
         * refused before submission instead of decoding the packet header as macroblocks. */
        {
            VASliceParameterBufferMPEG4 sp_f[2] = {sp, sp};
            VABufferID sp_fb = VA_INVALID_ID;
            const uint32_t refused_op = drv->counters.refused_op;
            sp_f[0].slice_data_flag = VA_SLICE_DATA_FLAG_BEGIN;
            sp_f[0].slice_data_size = 40u;
            sp_f[1].slice_data_flag = VA_SLICE_DATA_FLAG_END;
            sp_f[1].slice_data_offset = 40u;
            sp_f[1].slice_data_size = sizeof(bs2) - 40u;
            CHECK(vt.vaCreateBuffer(&ctx, ctx_s, VASliceParameterBufferType, sizeof(sp_f[0]), 2,
                                    sp_f, &sp_fb) == VA_STATUS_SUCCESS);
            CHECK(vt.vaBeginPicture(&ctx, ctx_s, surfs[2]) == VA_STATUS_SUCCESS);
            {
                VABufferID bufs[3] = {pic_p, sp_fb, sd2};
                CHECK(vt.vaRenderPicture(&ctx, ctx_s, bufs, 3) == VA_STATUS_SUCCESS);
            }
            CHECK(vt.vaEndPicture(&ctx, ctx_s) == VA_STATUS_ERROR_INVALID_PARAMETER);
            CHECK(hw.submit_count == 3u && drv->counters.refused_op == refused_op + 1u);
        }
        CHECK(vt.vaDestroyContext(&ctx, ctx_s) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroyConfig(&ctx, cfg_s) == VA_STATUS_SUCCESS);
    }

    /* Guard: a firmware the driver no longer loads panicked on a B-VOP split into video packets
     * (measured on one GMA 500 machine), so it is refused before submission; the engine and the
     * next picture are unaffected. */
    {
        uint8_t bs3[128];
        VABufferID sd3 = VA_INVALID_ID;
        uint32_t refused = drv->counters.refused_mpeg4_packets,
                 refused_op = drv->counters.refused_op;
        memset(bs3, 0x55, sizeof(bs3));
        /* At byte 40: B-VOP resync (17 zeros + '1'), 12-bit mb_num=80 (0x050), 5-bit qs=5, hec=0:
         * 00000000 00000000 01000001 01000000 1010xxxx -> 00 00 41 40 A5. */
        bs3[40] = 0x00u;
        bs3[41] = 0x00u;
        bs3[42] = 0x41u;
        bs3[43] = 0x40u;
        bs3[44] = 0xa5u;
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, sizeof(bs3), 1, bs3, &sd3) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[2]) == VA_STATUS_SUCCESS);
        {
            VABufferID bufs[3] = {pic_b, sp_b, sd3};
            CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 3) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_ERROR_DECODING_ERROR);
        CHECK(hw.submit_count == 3u);
        CHECK(drv->counters.refused_mpeg4_packets == refused + 1u &&
              drv->counters.refused_op == refused_op);
        /* A B-VOP sliced at its markers by the client (two VA slice elements, each after its
         * packet header) is refused too. */
        {
            VASliceParameterBufferMPEG4 sp2[2];
            VABufferID sp2_b = VA_INVALID_ID, sd4 = VA_INVALID_ID;
            memset(sp2, 0, sizeof(sp2));
            sp2[0] = sp;
            sp2[0].slice_data_size = 40u;
            sp2[1] = sp;
            sp2[1].slice_data_offset = 40u;
            sp2[1].slice_data_size = 88u;
            sp2[1].macroblock_number = 80u;
            CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceParameterBufferType, sizeof(sp2[0]), 2, sp2,
                                    &sp2_b) == VA_STATUS_SUCCESS);
            CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, sizeof(bs), 1, bs, &sd4) ==
                  VA_STATUS_SUCCESS);
            CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[2]) == VA_STATUS_SUCCESS);
            {
                VABufferID bufs[3] = {pic_b, sp2_b, sd4};
                CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 3) == VA_STATUS_SUCCESS);
            }
            CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_ERROR_DECODING_ERROR);
            CHECK(hw.submit_count == 3u && drv->counters.refused_mpeg4_packets == refused + 2u);
        }
        /* The same B-VOP without a packet header still decodes as one slice. */
        CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[2]) == VA_STATUS_SUCCESS);
        {
            VABufferID bufs[3] = {pic_b, sp_b, sd_b};
            CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 3) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
        CHECK(hw.submit_count == 4u && hw.last_submit.msg_count == 1u);
    }

    /* A quant_precision out of its range 3 to 9 is 5 for the front end too (FE_VOP_SPS0). */
    for (uint32_t precision = 5u; precision <= 12u; precision += 7u) {
        const uint32_t want = MSVDX_FE_VEC_REG(MSVDX_VEC_MPEG4_FE_VOP_SPS0);
        VAPictureParameterBufferMPEG4 pic_q = pic;
        VABufferID bufs[4] = {VA_INVALID_ID, iq_b, sp_b, sd_b};
        uint32_t w_i = 0u;
        pic_q.quant_precision = (uint8_t)precision;
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic_q), 1, &pic_q,
                                &bufs[0]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[2]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 4) == VA_STATUS_SUCCESS);
        CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
        while (w_i < 255u && rd32(hw.last_cmdbuf + w_i * 4u) != want)
            ++w_i;
        CHECK(w_i < 255u && rd32(hw.last_cmdbuf + (w_i + 1u) * 4u) == ((44u << 9) | (5u << 5)));
        CHECK(vt.vaDestroyBuffer(&ctx, bufs[0]) == VA_STATUS_SUCCESS);
    }

    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* Whether the driver's lock is free while a copy from or into a surface runs: the surface's pages
 * are made inaccessible, and the fault the copy takes asks the lock, then opens the pages again. */
static pthread_mutex_t *g_probe_lock;
static void *g_probe_page;
static size_t g_probe_len;
static int g_probe_free = -1;
/* With a free lock, the fault may destroy an image whose buffer the read is filling. */
static struct VADriverContext *g_probe_ctx;
static VAImageID g_probe_destroy = VA_INVALID_ID;
static VAStatus g_probe_destroy_st;

static void probe_fault(int sig, siginfo_t *si, void *uc)
{
    (void)sig;
    (void)si;
    (void)uc;
    g_probe_free = pthread_mutex_trylock(g_probe_lock) == 0;
    if (g_probe_free)
        pthread_mutex_unlock(g_probe_lock);
    if (g_probe_free && g_probe_destroy != VA_INVALID_ID) {
        g_probe_destroy_st = g_probe_ctx->vtable->vaDestroyImage(g_probe_ctx, g_probe_destroy);
        g_probe_destroy = VA_INVALID_ID;
    }
    (void)mprotect(g_probe_page, g_probe_len, PROT_READ | PROT_WRITE);
}

static void probe_arm(pthread_mutex_t *lock, void *page, size_t bytes, struct sigaction *old)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = probe_fault;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    g_probe_lock = lock;
    g_probe_page = page;
    g_probe_len = (bytes + 4095u) & ~(size_t)4095u;
    g_probe_free = -1;
    CHECK(sigaction(SIGSEGV, &sa, old) == 0);
    CHECK(mprotect(page, g_probe_len, PROT_NONE) == 0);
}

static void copyback_lock(struct VADriverContext *ctx, struct VADriverVTable *vt,
                          struct pb_va_driver *drv, VAImageFormat *fmt)
{
    /* 4e. A frame's CPU memory is recycled: an image's (FFmpeg creates and destroys one a frame)
     * and a snapshot's share the driver's spare. A read in flight defers its buffer's
     * destruction until it ends, and the reads run with the driver's lock free. */
    VASurfaceID sf = VA_INVALID_SURFACE;
    VAImage a, c;
    uint8_t *pa = NULL, *pc = NULL;
    struct pb_va_buffer *bb;
    struct pb_va_surface *s;
    struct sigaction old;
    CHECK(vt->vaCreateSurfaces(ctx, 100, 60, VA_RT_FORMAT_YUV420, 1, &sf) == VA_STATUS_SUCCESS);
    s = pb_va_lookup_surface(drv, sf);
    memset(s->bo.cpu, 0x5a, s->bo.size);
    CHECK(vt->vaCreateImage(ctx, fmt, 100, 60, &a) == VA_STATUS_SUCCESS);
    CHECK(vt->vaMapBuffer(ctx, a.buf, (void **)&pa) == VA_STATUS_SUCCESS && pa);
    CHECK(vt->vaUnmapBuffer(ctx, a.buf) == VA_STATUS_SUCCESS);
    CHECK(vt->vaDestroyImage(ctx, a.image_id) == VA_STATUS_SUCCESS);
    CHECK(drv->spare_cpu == pa);
    CHECK(vt->vaCreateImage(ctx, fmt, 100, 60, &c) == VA_STATUS_SUCCESS);
    CHECK(vt->vaMapBuffer(ctx, c.buf, (void **)&pc) == VA_STATUS_SUCCESS && pc == pa);
    CHECK(vt->vaUnmapBuffer(ctx, c.buf) == VA_STATUS_SUCCESS && !drv->spare_cpu);
    probe_arm(&drv->lock, s->bo.cpu, s->bo.size, &old);
    CHECK(vt->vaGetImage(ctx, sf, 0, 0, 100, 60, c.image_id) == VA_STATUS_SUCCESS);
    CHECK(sigaction(SIGSEGV, &old, NULL) == 0);
    CHECK(g_probe_free == 1 && pc[0] == 0x5au && pc[c.offsets[1]] == 0x5au);
    bb = pb_va_lookup_buffer(drv, c.buf);
    CHECK(bb && bb->cpu_readers == 0u);
    bb->cpu_readers = 1u; /* a read in flight */
    CHECK(vt->vaDestroyImage(ctx, c.image_id) == VA_STATUS_SUCCESS);
    CHECK(pb_va_lookup_buffer(drv, c.buf) == bb && bb->destroy_pending);
    bb->cpu_readers = 0u;
    pb_va_free_released_buffers(drv);
    CHECK(pb_va_lookup_buffer(drv, c.buf) == NULL && drv->spare_cpu == pa);
    /* vaDestroyImage while the read fills its buffer: the read ends, then the buffer goes. */
    CHECK(vt->vaCreateImage(ctx, fmt, 100, 60, &c) == VA_STATUS_SUCCESS);
    g_probe_ctx = ctx;
    g_probe_destroy = c.image_id;
    g_probe_destroy_st = VA_STATUS_ERROR_OPERATION_FAILED;
    probe_arm(&drv->lock, s->bo.cpu, s->bo.size, &old);
    CHECK(vt->vaGetImage(ctx, sf, 0, 0, 100, 60, c.image_id) == VA_STATUS_SUCCESS);
    CHECK(sigaction(SIGSEGV, &old, NULL) == 0);
    CHECK(g_probe_free == 1 && g_probe_destroy_st == VA_STATUS_SUCCESS);
    CHECK(pb_va_lookup_buffer(drv, c.buf) == NULL && drv->pending_buffers == 0u &&
          drv->spare_cpu == pa);
#if VA_CHECK_VERSION(1, 21, 0)
    {
        VAImage gone;
        uint8_t *pg = NULL;
        /* The same for a read-only map: the map fails, its buffer goes after the read. */
        CHECK(vt->vaDeriveImage(ctx, sf, &gone) == VA_STATUS_SUCCESS);
        g_probe_destroy = gone.image_id;
        g_probe_destroy_st = VA_STATUS_ERROR_OPERATION_FAILED;
        probe_arm(&drv->lock, s->bo.cpu, s->bo.size, &old);
        CHECK(vt->vaMapBuffer2(ctx, gone.buf, (void **)&pg, VA_MAPBUFFER_FLAG_READ) ==
                  VA_STATUS_ERROR_INVALID_BUFFER &&
              !pg);
        CHECK(sigaction(SIGSEGV, &old, NULL) == 0);
        CHECK(g_probe_free == 1 && g_probe_destroy_st == VA_STATUS_SUCCESS);
        CHECK(pb_va_lookup_buffer(drv, gone.buf) == NULL && drv->pending_buffers == 0u &&
              drv->spare_cpu == pa);
    }
    {
        VAImage der;
        uint8_t *ps = NULL;
        CHECK(vt->vaDeriveImage(ctx, sf, &der) == VA_STATUS_SUCCESS);
        probe_arm(&drv->lock, s->bo.cpu, s->bo.size, &old);
        CHECK(vt->vaMapBuffer2(ctx, der.buf, (void **)&ps, VA_MAPBUFFER_FLAG_READ) ==
              VA_STATUS_SUCCESS);
        CHECK(sigaction(SIGSEGV, &old, NULL) == 0);
        CHECK(g_probe_free == 1 && ps == pa && ps[0] == 0x5au);
        CHECK(vt->vaUnmapBuffer(ctx, der.buf) == VA_STATUS_SUCCESS);
        CHECK(vt->vaDestroyImage(ctx, der.image_id) == VA_STATUS_SUCCESS);
    }
#endif
    CHECK(vt->vaDestroySurfaces(ctx, &sf, 1) == VA_STATUS_SUCCESS);
}

static void test_surface_entry_guards(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    struct pb_va_driver *drv;
    VAConfigID cfg_m2 = VA_INVALID_ID, cfg_h264 = VA_INVALID_ID;
    VAContextID vactx = VA_INVALID_ID, vactx2 = VA_INVALID_ID;
    VASurfaceID surf = VA_INVALID_SURFACE, surf2 = VA_INVALID_SURFACE;
    VAImage img, derived;
    VAImageFormat fmt;
    VASurfaceStatus sst = VASurfaceReady;
    uint8_t *p = NULL;
    uint32_t i, before_wait;

    memset(&hw, 0, sizeof(hw));
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_MPEG2 | PB_VA_CAP_H264 | PB_VA_CAP_MPEG4;
    ops = make_ops(&hw);
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    CHECK(pb_va_init_with_ops(&ctx, 5, &ops) == VA_STATUS_SUCCESS);
    drv = (struct pb_va_driver *)ctx.pDriverData;

    /* 1. vaSyncSurface2 / vaMapBuffer2 wired into vtable (not truncated). */
    CHECK(vt.vaSyncSurface2 != NULL);
#if VA_CHECK_VERSION(1, 21, 0)
    CHECK(vt.vaMapBuffer2 != NULL);
#endif

    /* 2. transfer_nv12_locked rejects 32-bit wraparound (sx=1, w=UINT32_MAX). */
    CHECK(vt.vaCreateSurfaces(&ctx, 64, 64, VA_RT_FORMAT_YUV420, 1, &surf) == VA_STATUS_SUCCESS);
    memset(&fmt, 0, sizeof(fmt));
    fmt.fourcc = VA_FOURCC_NV12;
    CHECK(vt.vaCreateImage(&ctx, &fmt, 64, 64, &img) == VA_STATUS_SUCCESS);
    CHECK(vt.vaGetImage(&ctx, surf, 1, 0, UINT32_MAX, 16u, img.image_id) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(vt.vaPutImage(&ctx, surf, img.image_id, 0, 0, 16u, UINT32_MAX, 1, 1, 16u, UINT32_MAX) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);

    /* 3. pb_query_surface_status preserves GPU decode error (VASurfaceSkipped + Sync error). */
    pb_va_lookup_surface(drv, surf)->submitted = true;
    hw.wait_rc = -EIO;
    CHECK(vt.vaQuerySurfaceStatus(&ctx, surf, &sst) == VA_STATUS_SUCCESS &&
          sst == VASurfaceSkipped);
    CHECK(vt.vaSyncSurface(&ctx, surf) == VA_STATUS_ERROR_DECODING_ERROR);
    hw.wait_rc = 0;

    /* 4. pb_put_image syncs an in-flight submitted surface before CPU copy. */
    pb_va_lookup_surface(drv, surf)->submitted = true;
    pb_va_lookup_surface(drv, surf)->last_failed = false;
    before_wait = hw.wait_calls;
    CHECK(vt.vaPutImage(&ctx, surf, img.image_id, 0, 0, 64u, 64u, 0, 0, 64u, 64u) ==
          VA_STATUS_SUCCESS);
    CHECK(hw.wait_calls == before_wait + 1u);

    /* 4a. A CPU writer also waits, under the lock, for the GPU jobs still reading the
     * surface's BO (vaPutSurface's draw sets no decode fence); a busy reader keeps the bytes. */
    {
        struct pb_va_surface *s = pb_va_lookup_surface(drv, surf);
        const uint32_t waits = hw.bo_waits;
        uint8_t *dst = (uint8_t *)s->bo.cpu;
        hw.bo_wait_lock = &drv->lock;
        CHECK(vt.vaPutImage(&ctx, surf, img.image_id, 0, 0, 64u, 64u, 0, 0, 64u, 64u) ==
              VA_STATUS_SUCCESS);
        CHECK(hw.bo_waits == waits + 1u && hw.last_bo_wait_count == 1u &&
              hw.last_bo_wait[0].handle == s->bo.handle && hw.last_bo_wait[0].write);
        CHECK(vt.vaMapBuffer(&ctx, img.buf, (void **)&p) == VA_STATUS_SUCCESS && p != NULL);
        memset(p, 0x11, 64u);
        CHECK(vt.vaUnmapBuffer(&ctx, img.buf) == VA_STATUS_SUCCESS);
        p = NULL;
        dst[0] = 0x22u;
        hw.bo_wait_rc = 1;
        CHECK(vt.vaPutImage(&ctx, surf, img.image_id, 0, 0, 64u, 64u, 0, 0, 64u, 64u) ==
              VA_STATUS_ERROR_TIMEDOUT);
        CHECK(dst[0] == 0x22u);
        hw.bo_wait_rc = -EIO;
        CHECK(vt.vaPutImage(&ctx, surf, img.image_id, 0, 0, 64u, 64u, 0, 0, 64u, 64u) ==
              VA_STATUS_ERROR_OPERATION_FAILED);
        CHECK(dst[0] == 0x22u);
        hw.bo_wait_rc = 0;
        /* a derived image's writable map after its surface is destroyed waits the same */
        {
            VASurfaceID gone;
            VAImage der;
            uint32_t handle;
            uint8_t *pd = NULL;
            CHECK(vt.vaCreateSurfaces(&ctx, 64, 64, VA_RT_FORMAT_YUV420, 1, &gone) ==
                  VA_STATUS_SUCCESS);
            CHECK(vt.vaDeriveImage(&ctx, gone, &der) == VA_STATUS_SUCCESS);
            handle = pb_va_lookup_surface(drv, gone)->bo.handle;
            CHECK(vt.vaDestroySurfaces(&ctx, &gone, 1) == VA_STATUS_SUCCESS);
            hw.bo_wait_rc = 1;
            CHECK(vt.vaMapBuffer(&ctx, der.buf, (void **)&pd) == VA_STATUS_ERROR_TIMEDOUT && !pd);
            hw.bo_wait_rc = 0;
            CHECK(vt.vaMapBuffer(&ctx, der.buf, (void **)&pd) == VA_STATUS_SUCCESS && pd);
            CHECK(hw.last_bo_wait_count == 1u && hw.last_bo_wait[0].handle == handle &&
                  hw.last_bo_wait[0].write);
            CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
            CHECK(vt.vaDestroyImage(&ctx, der.image_id) == VA_STATUS_SUCCESS);
        }
        hw.bo_wait_lock = NULL;
    }

    /* 4b. NV12 transfers copy every chroma row the luma rows touch: an odd height
     * or an odd y keeps the last chroma row, as Mesa rounds up. */
    {
        struct pb_va_surface *s = pb_va_lookup_surface(drv, surf);
        uint8_t *surf_uv = (uint8_t *)s->bo.cpu + s->chroma_offset, *img_uv;
        CHECK(vt.vaMapBuffer(&ctx, img.buf, (void **)&p) == VA_STATUS_SUCCESS && p != NULL);
        img_uv = p + img.offsets[1];
        memset(surf_uv, 0x5a, (size_t)s->stride * 32u);
        memset(img_uv, 0, (size_t)img.pitches[1] * 32u);
        CHECK(vt.vaGetImage(&ctx, surf, 0, 0, 64u, 63u, img.image_id) == VA_STATUS_SUCCESS);
        CHECK(img_uv[(size_t)img.pitches[1] * 31u] == 0x5au); /* row 31 holds luma row 62 */
        memset(img_uv, 0xa5, (size_t)img.pitches[1] * 32u);
        CHECK(vt.vaPutImage(&ctx, surf, img.image_id, 0, 1, 64u, 2u, 0, 1, 64u, 2u) ==
              VA_STATUS_SUCCESS);
        CHECK(surf_uv[0] == 0xa5u && surf_uv[s->stride] == 0xa5u); /* luma rows 1 and 2 */
        CHECK(surf_uv[(size_t)s->stride * 2u] == 0x5au);
        CHECK(vt.vaUnmapBuffer(&ctx, img.buf) == VA_STATUS_SUCCESS);
        p = NULL;
    }
    CHECK(vt.vaDestroyImage(&ctx, img.image_id) == VA_STATUS_SUCCESS);

    /* 4c. Unequal y parity at the bottom edge takes the shorter chroma span: odd source y=1 to
     * even destination y=1078 of 1080 rows writes chroma row 539 only. Row 540 is the plane's
     * alignment padding here; on a 1088-row surface the same row lies past the BO. */
    {
        VASurfaceID tall = VA_INVALID_SURFACE;
        VAImage src;
        struct pb_va_surface *s;
        uint8_t *surf_uv;
        CHECK(vt.vaCreateSurfaces(&ctx, 64, 1080, VA_RT_FORMAT_YUV420, 1, &tall) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateImage(&ctx, &fmt, 64, 64, &src) == VA_STATUS_SUCCESS);
        s = pb_va_lookup_surface(drv, tall);
        surf_uv = (uint8_t *)s->bo.cpu + s->chroma_offset;
        CHECK(s->chroma_offset / s->stride == 1088u); /* 544 chroma rows, 540 in use */
        CHECK(vt.vaMapBuffer(&ctx, src.buf, (void **)&p) == VA_STATUS_SUCCESS && p != NULL);
        memset(p + src.offsets[1], 0xa5, (size_t)src.pitches[1] * 2u);
        CHECK(vt.vaUnmapBuffer(&ctx, src.buf) == VA_STATUS_SUCCESS);
        p = NULL;
        memset(surf_uv, 0x5a, (size_t)s->stride * 544u);
        CHECK(vt.vaPutImage(&ctx, tall, src.image_id, 0, 1, 64u, 2u, 0, 1078, 64u, 2u) ==
              VA_STATUS_SUCCESS);
        CHECK(surf_uv[(size_t)s->stride * 539u] == 0xa5u);
        CHECK(surf_uv[(size_t)s->stride * 540u] == 0x5au);
        CHECK(vt.vaDestroyImage(&ctx, src.image_id) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroySurfaces(&ctx, &tall, 1) == VA_STATUS_SUCCESS);
    }

    /* 4d. Copy-back reads the WC surface with aligned 16-byte loads: every source x and width
     * copies exactly the box's bytes (the destination around it keeps its bytes). On GMA 500 a
     * derived image's read-only map is a snapshot of the image's rows that each such map
     * refreshes, and the next derived image takes over its memory; on GMA 600 it is the surface. */
    {
        static const uint32_t xs[] = {0u, 1u, 7u, 15u, 16u, 17u, 31u};
        static const uint32_t ws[] = {1u, 2u, 15u, 16u, 17u, 33u, 64u, 69u};
        VASurfaceID odd = VA_INVALID_SURFACE;
        VAImage dst, der;
        struct pb_va_surface *s;
        uint8_t *bo, *snap = NULL, *again = NULL, *direct = NULL, *gma600 = NULL;
        uint32_t xi, wi, row, col, bad = 0u;
        CHECK(vt.vaCreateSurfaces(&ctx, 100, 60, VA_RT_FORMAT_YUV420, 1, &odd) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateImage(&ctx, &fmt, 100, 60, &dst) == VA_STATUS_SUCCESS);
        s = pb_va_lookup_surface(drv, odd);
        bo = (uint8_t *)s->bo.cpu;
        for (row = 0; row < s->bo.size; ++row)
            bo[row] = (uint8_t)(row * 7u + (row >> 8));
        CHECK(vt.vaMapBuffer(&ctx, dst.buf, (void **)&p) == VA_STATUS_SUCCESS && p != NULL);
        for (xi = 0; xi < sizeof(xs) / sizeof(xs[0]); ++xi)
            for (wi = 0; wi < sizeof(ws) / sizeof(ws[0]); ++wi) {
                const uint32_t x = xs[xi], w = ws[wi];
                if (x + w > 100u)
                    continue;
                memset(p, 0xee, dst.data_size);
                CHECK(vt.vaGetImage(&ctx, odd, (int)x, 3, w, 5u, dst.image_id) ==
                      VA_STATUS_SUCCESS);
                for (row = 0; row < 7u; ++row)
                    for (col = 0; col < 100u; ++col) {
                        const uint8_t got = p[(size_t)row * dst.pitches[0] + col];
                        const bool in = row < 5u && col < w;
                        const uint8_t want =
                            in ? bo[(size_t)(row + 3u) * s->stride + x + col] : 0xeeu;
                        bad += got != want;
                    }
            }
        CHECK(bad == 0u);
        CHECK(vt.vaUnmapBuffer(&ctx, dst.buf) == VA_STATUS_SUCCESS);
        p = NULL;
        CHECK(vt.vaDestroyImage(&ctx, dst.image_id) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDeriveImage(&ctx, odd, &der) == VA_STATUS_SUCCESS);
#if VA_CHECK_VERSION(1, 21, 0)
        CHECK(vt.vaMapBuffer2(&ctx, der.buf, (void **)&snap, VA_MAPBUFFER_FLAG_READ) ==
                  VA_STATUS_SUCCESS &&
              snap && snap != bo);
        for (row = 0; row < 60u + 30u; ++row) {
            const size_t at = row < 60u ? (size_t)row * s->stride
                                        : s->chroma_offset + (size_t)(row - 60u) * s->stride;
            bad += memcmp(snap + at, bo + at, 100u) != 0;
        }
        CHECK(bad == 0u);
        CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
        bo[s->stride + 5u] ^= 0xffu;
        CHECK(vt.vaMapBuffer2(&ctx, der.buf, (void **)&again, VA_MAPBUFFER_FLAG_READ) ==
                  VA_STATUS_SUCCESS &&
              again == snap && again[s->stride + 5u] == bo[s->stride + 5u]);
        CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroyImage(&ctx, der.image_id) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDeriveImage(&ctx, odd, &der) == VA_STATUS_SUCCESS);
        again = NULL;
        CHECK(vt.vaMapBuffer2(&ctx, der.buf, (void **)&again, VA_MAPBUFFER_FLAG_READ) ==
                  VA_STATUS_SUCCESS &&
              again == snap && memcmp(again, bo, 100u) == 0);
        CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
        drv->info.chip_id = 0x4102u;
        CHECK(vt.vaMapBuffer2(&ctx, der.buf, (void **)&gma600, VA_MAPBUFFER_FLAG_READ) ==
                  VA_STATUS_SUCCESS &&
              gma600 == bo);
        CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
        drv->info.chip_id = 0x8108u;
#endif
        CHECK(vt.vaMapBuffer(&ctx, der.buf, (void **)&direct) == VA_STATUS_SUCCESS && direct == bo);
        CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroyImage(&ctx, der.image_id) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroySurfaces(&ctx, &odd, 1) == VA_STATUS_SUCCESS);
        (void)snap;
        (void)again;
        (void)gma600;
    }
    copyback_lock(&ctx, &vt, drv, &fmt);

    /* 5. pb_derive_image refcounts BO: vaDestroySurfaces before vaDestroyImage stays safe. */
    CHECK(vt.vaDeriveImage(&ctx, surf, &derived) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroySurfaces(&ctx, &surf, 1) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 1u); /* Derived image keeps BO alive! */
    CHECK(vt.vaMapBuffer(&ctx, derived.buf, (void **)&p) == VA_STATUS_SUCCESS && p != NULL);
    p[0] = 0x3cu;
    CHECK(vt.vaUnmapBuffer(&ctx, derived.buf) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroyImage(&ctx, derived.image_id) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u);

    /* 6. Generation-tagged IDs prevent stale ID ABA after destroy + recreate. */
    CHECK(vt.vaCreateSurfaces(&ctx, 64, 64, VA_RT_FORMAT_YUV420, 1, &surf2) == VA_STATUS_SUCCESS);
    CHECK(surf2 != surf);
    CHECK(pb_va_lookup_surface(drv, surf) == NULL);
    CHECK(vt.vaDestroySurfaces(&ctx, &surf2, 1) == VA_STATUS_SUCCESS);

    /* 7. hw_context_id stays within 1..PB_VA_MAX_CONTEXTS across 300 create/destroy cycles. */
    CHECK(vt.vaCreateConfig(&ctx, VAProfileMPEG2Main, VAEntrypointVLD, NULL, 0, &cfg_m2) ==
          VA_STATUS_SUCCESS);
    for (i = 0; i < 300u; ++i) {
        struct pb_va_context *c;
        CHECK(vt.vaCreateContext(&ctx, cfg_m2, 64, 64, 0, NULL, 0, &vactx) == VA_STATUS_SUCCESS);
        c = (struct pb_va_context *)PB_VA_LOOKUP(drv, contexts, PB_VA_ID_TAG_CONTEXT, vactx);
        CHECK(c != NULL && c->hw_context_id >= 1u && c->hw_context_id <= PB_VA_MAX_CONTEXTS);
        CHECK(vt.vaDestroyContext(&ctx, vactx) == VA_STATUS_SUCCESS);
    }

    /* 8. pb_render_picture [SliceData1, SliceParam1, SliceData2, SliceParam2] preserves pairing. */
    CHECK(vt.vaCreateSurfaces(&ctx, 1280, 720, VA_RT_FORMAT_YUV420, 1, &surf) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, cfg_m2, 1280, 720, 0, &surf, 1, &vactx) == VA_STATUS_SUCCESS);
    {
        VAPictureParameterBufferMPEG2 pic;
        VASliceParameterBufferMPEG2 sp1, sp2;
        uint8_t bs1[16] = {1}, bs2[16] = {2};
        VABufferID b_pic, b_sd1, b_sp1, b_sd2, b_sp2;
        struct pb_va_context *c;
        memset(&pic, 0, sizeof(pic));
        memset(&sp1, 0, sizeof(sp1));
        memset(&sp2, 0, sizeof(sp2));
        pic.horizontal_size = 1280;
        pic.vertical_size = 720;
        pic.picture_coding_type = 1;
        pic.picture_coding_extension.bits.progressive_frame = 0; /* 720i -> coded_h = 736 */
        pic.picture_coding_extension.bits.picture_structure = 3;
        pic.picture_coding_extension.bits.is_first_field = 1;
        sp1.slice_data_size = sizeof(bs1);
        sp1.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
        sp2.slice_data_size = sizeof(bs2);
        sp2.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
        sp2.slice_vertical_position = 1;
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                                &b_pic) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, sizeof(bs1), 1, bs1, &b_sd1) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceParameterBufferType, sizeof(sp1), 1, &sp1,
                                &b_sp1) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, sizeof(bs2), 1, bs2, &b_sd2) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceParameterBufferType, sizeof(sp2), 1, &sp2,
                                &b_sp2) == VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vactx, surf) == VA_STATUS_SUCCESS);
        {
            VABufferID bufs[5] = {b_pic, b_sd1, b_sp1, b_sd2, b_sp2};
            CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 5) == VA_STATUS_SUCCESS);
        }
        c = (struct pb_va_context *)PB_VA_LOOKUP(drv, contexts, PB_VA_ID_TAG_CONTEXT, vactx);
        CHECK(c->slice_pair_count == 2u && c->slice_data_bufs[0] == b_sd1 &&
              c->slice_data_bufs[1] == b_sd2);
        /* Also exercises 1280x720 interlaced MPEG-2 (coded_h=736 <= aligned_h=736). */
        CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);

        /* 8b. Multi-slice standard [SP0, SD0], [SP1, SD1], [SP2, SD2], [SP3, SD3] with distinct
         * increasing slice sizes must pair each SP with its own SD (not stale SD0). */
        {
            static const uint32_t szs[4] = {12u, 24u, 36u, 48u};
            uint8_t bs_var[48];
            VABufferID sps[4], sds[4];
            uint32_t s_i;
            memset(bs_var, 0xaa, sizeof(bs_var));
            CHECK(vt.vaBeginPicture(&ctx, vactx, surf) == VA_STATUS_SUCCESS);
            CHECK(vt.vaRenderPicture(&ctx, vactx, &b_pic, 1) == VA_STATUS_SUCCESS);
            for (s_i = 0; s_i < 4u; ++s_i) {
                VASliceParameterBufferMPEG2 sp;
                VABufferID pair[2];
                memset(&sp, 0, sizeof(sp));
                sp.slice_data_size = szs[s_i];
                sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
                sp.slice_vertical_position = s_i;
                CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceParameterBufferType, sizeof(sp), 1, &sp,
                                        &sps[s_i]) == VA_STATUS_SUCCESS);
                CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, szs[s_i], 1, bs_var,
                                        &sds[s_i]) == VA_STATUS_SUCCESS);
                pair[0] = sps[s_i];
                pair[1] = sds[s_i];
                CHECK(vt.vaRenderPicture(&ctx, vactx, pair, 2) == VA_STATUS_SUCCESS);
            }
            CHECK(c->slice_pair_count == 4u && c->slice_data_bufs[0] == sds[0] &&
                  c->slice_data_bufs[1] == sds[1] && c->slice_data_bufs[2] == sds[2] &&
                  c->slice_data_bufs[3] == sds[3]);
            CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
            CHECK(hw.last_submit.msg_count == 4u);

            /* Unpaired trailing SP after [SP0, SD0] must fail instead of binding stale SD0. */
            CHECK(vt.vaBeginPicture(&ctx, vactx, surf) == VA_STATUS_SUCCESS);
            {
                VABufferID bad_seq[4] = {b_pic, sps[0], sds[0], sps[1]};
                CHECK(vt.vaRenderPicture(&ctx, vactx, bad_seq, 4) == VA_STATUS_SUCCESS);
            }
            CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_ERROR_INVALID_BUFFER);

            /* Mixed order [SD0, SP0, SP1, SD1]: SP1 pairs with SD1, not the consumed SD0. */
            CHECK(vt.vaBeginPicture(&ctx, vactx, surf) == VA_STATUS_SUCCESS);
            {
                VABufferID mixed[5] = {b_pic, sds[0], sps[0], sps[1], sds[1]};
                CHECK(vt.vaRenderPicture(&ctx, vactx, mixed, 5) == VA_STATUS_SUCCESS);
            }
            CHECK(c->slice_pair_count == 2u && c->slice_data_bufs[0] == sds[0] &&
                  c->slice_data_bufs[1] == sds[1]);
            CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
        }
    }
    CHECK(vt.vaDestroyContext(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroySurfaces(&ctx, &surf, 1) == VA_STATUS_SUCCESS);

    /* 9. H.264 16px field picture (height_mb=1, field_pic=1) is rejected without underflow. */
    CHECK(vt.vaCreateConfig(&ctx, VAProfileH264Main, VAEntrypointVLD, NULL, 0, &cfg_h264) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateSurfaces(&ctx, 16, 16, VA_RT_FORMAT_YUV420, 1, &surf) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, cfg_h264, 80, 16, 0, &surf, 1, &vactx2) == VA_STATUS_SUCCESS);
    {
        VAPictureParameterBufferH264 pic;
        VASliceParameterBufferH264 sp;
        uint8_t bs[16] = {0};
        VABufferID b_pic, b_sp, b_sd;
        memset(&pic, 0, sizeof(pic));
        memset(&sp, 0, sizeof(sp));
        pic.CurrPic.picture_id = surf;
        pic.picture_width_in_mbs_minus1 = 0;
        pic.picture_height_in_mbs_minus1 = 0;
        pic.pic_fields.bits.field_pic_flag = 1;
        sp.slice_data_size = sizeof(bs);
        sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
        CHECK(vt.vaCreateBuffer(&ctx, vactx2, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                                &b_pic) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx2, VASliceParameterBufferType, sizeof(sp), 1, &sp,
                                &b_sp) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx2, VASliceDataBufferType, sizeof(bs), 1, bs, &b_sd) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vactx2, surf) == VA_STATUS_SUCCESS);
        {
            VABufferID bufs[3] = {b_pic, b_sp, b_sd};
            CHECK(vt.vaRenderPicture(&ctx, vactx2, bufs, 3) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaEndPicture(&ctx, vactx2) == VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
    }

    /* 10. Unsupported VASurfaceAttribMemoryType is rejected cleanly. */
    {
        VASurfaceAttrib bad_attr;
        memset(&bad_attr, 0, sizeof(bad_attr));
        bad_attr.type = VASurfaceAttribMemoryType;
        bad_attr.flags = VA_SURFACE_ATTRIB_SETTABLE;
        bad_attr.value.type = VAGenericValueTypeInteger;
        bad_attr.value.value.i = (int)VA_SURFACE_ATTRIB_MEM_TYPE_USER_PTR;
        CHECK(vt.vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 64u, 64u, &surf2, 1u, &bad_attr,
                                   1u) == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
        /* An import (a descriptor with DRM_PRIME or DRM_PRIME_2) is refused the same way,
         * whatever the attributes' order. */
        VADRMPRIMESurfaceDescriptor desc;
        memset(&desc, 0, sizeof(desc));
        VASurfaceAttrib imp[2];
        memset(imp, 0, sizeof(imp));
        imp[0].type = VASurfaceAttribMemoryType;
        imp[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
        imp[0].value.type = VAGenericValueTypeInteger;
        imp[0].value.value.i = (int)VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
        imp[1].type = VASurfaceAttribExternalBufferDescriptor;
        imp[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
        imp[1].value.type = VAGenericValueTypePointer;
        imp[1].value.value.p = &desc;
        const uint32_t live = hw.live_bos;
        CHECK(vt.vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 64u, 64u, &surf2, 1u, imp, 2u) ==
              VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
        const VASurfaceAttrib swapped[2] = {imp[1], imp[0]};
        CHECK(vt.vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 64u, 64u, &surf2, 1u,
                                   (VASurfaceAttrib *)swapped,
                                   2u) == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
        CHECK(hw.live_bos == live);
    }

    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* H.264 is offered from five macroblocks a row on, by the attribute and by the context; the other
 * codecs and an unknown config from one. */
static void test_smallest_width(void)
{
    static const struct {
        VAProfile profile;
        int least;
    } cases[] = {{VAProfileH264ConstrainedBaseline, 80},
                 {VAProfileH264Main, 80},
                 {VAProfileH264High, 80},
                 {VAProfileMPEG2Main, 16},
                 {VAProfileMPEG4Simple, 16},
                 {VAProfileVC1Advanced, 16}};
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverVTable vt = {0};
    struct VADriverContext ctx = {.vtable = &vt};
    struct pb_va_driver *drv;
    VASurfaceAttrib attrs[6];
    unsigned int count = 6u;

    memset(&hw, 0, sizeof(hw));
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_MPEG2 | PB_VA_CAP_H264 | PB_VA_CAP_MPEG4 | PB_VA_CAP_VC1;
    hw.next_va = UINT32_C(0x60000000);
    ops = make_ops(&hw);
    CHECK(pb_va_init_with_ops(&ctx, 7, &ops) == VA_STATUS_SUCCESS);
    drv = (struct pb_va_driver *)ctx.pDriverData;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        /* The shown width may end within the last macroblock. */
        const int least = cases[i].least, shown = least == 16 ? 16 : least - 15;
        const uint32_t refused = drv->counters.refused_dims;
        VAConfigID cfg = VA_INVALID_ID;
        VAContextID vc = VA_INVALID_ID;
        CHECK(vt.vaCreateConfig(&ctx, cases[i].profile, VAEntrypointVLD, NULL, 0, &cfg) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaQuerySurfaceAttributes(&ctx, cfg, attrs, &count) == VA_STATUS_SUCCESS &&
              count == 6u && attrs[2].type == VASurfaceAttribMinWidth &&
              attrs[2].value.value.i == least && attrs[4].value.value.i == 16);
        CHECK(vt.vaCreateContext(&ctx, cfg, shown - 1, 240, 0, NULL, 0, &vc) ==
              VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
        CHECK(drv->counters.refused_dims == refused + 1u);
        CHECK(vt.vaCreateContext(&ctx, cfg, shown, 16, 0, NULL, 0, &vc) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroyContext(&ctx, vc) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroyConfig(&ctx, cfg) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaQuerySurfaceAttributes(&ctx, VA_INVALID_ID, attrs, &count) == VA_STATUS_SUCCESS &&
          attrs[2].value.value.i == 16);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

static void test_vc1_end_picture_e2e(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverVTable vt = {0};
    struct VADriverContext ctx = {.vtable = &vt};
    struct pb_va_driver *drv;
    VAConfigID cfg_s = VA_INVALID_ID, cfg_m = VA_INVALID_ID, cfg_a = VA_INVALID_ID;
    VAContextID vc_s = VA_INVALID_ID, vc_m = VA_INVALID_ID, vc_a = VA_INVALID_ID;
    VASurfaceID surfs[4] = {0};
    uint8_t bs[64];
    uint8_t bp[64];
    VAPictureParameterBufferVC1 pic;
    VASliceParameterBufferVC1 sp;
    VABufferID b_pic, b_bp, b_sp, b_sd;

    memset(&hw, 0, sizeof(hw));
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x4102u;
    hw.info.stride_mask = POULSBO_STRIDES | POULSBACK_VIDEO_STRIDE_1280;
    hw.info.codec_caps = PB_VA_CAP_MPEG2 | PB_VA_CAP_H264 | PB_VA_CAP_MPEG4 | PB_VA_CAP_VC1;
    hw.next_va = 0x60000000u;
    ops = make_ops(&hw);
    CHECK(pb_va_init_with_ops(&ctx, 11, &ops) == VA_STATUS_SUCCESS);
    drv = (struct pb_va_driver *)ctx.pDriverData;

    memset(bs, 0x5au, sizeof(bs));
    memset(bp, 0x22u, sizeof(bp));

    /* 1. Simple I + P (odd MB count 3x3=9, packed SKIPMB odd tail cleared, MVMODE swap). */
    CHECK(vt.vaCreateConfig(&ctx, VAProfileVC1Simple, VAEntrypointVLD, NULL, 0, &cfg_s) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateSurfaces(&ctx, 48, 48, VA_RT_FORMAT_YUV420, 4, surfs) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, cfg_s, 48, 48, 0, surfs, 4, &vc_s) == VA_STATUS_SUCCESS);
    memset(&pic, 0, sizeof(pic));
    pic.forward_reference_picture = VA_INVALID_SURFACE;
    pic.backward_reference_picture = VA_INVALID_SURFACE;
    pic.inloop_decoded_picture = VA_INVALID_SURFACE;
    pic.sequence_fields.bits.profile = 0u;
    pic.coded_width = 48u;
    pic.coded_height = 48u;
    pic.fast_uvmc_flag = 1u;
    pic.pic_quantizer_fields.bits.pic_quantizer_scale = 6u;
    pic.pic_quantizer_fields.bits.pic_quantizer_type = 1u;
    pic.picture_fields.bits.picture_type = 0u;
    memset(&sp, 0, sizeof(sp));
    sp.slice_data_size = sizeof(bs);
    sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    sp.macroblock_offset = 16u;
    CHECK(vt.vaCreateBuffer(&ctx, vc_s, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &b_pic) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vc_s, VASliceParameterBufferType, sizeof(sp), 1, &sp, &b_sp) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vc_s, VASliceDataBufferType, sizeof(bs), 1, bs, &b_sd) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaBeginPicture(&ctx, vc_s, surfs[0]) == VA_STATUS_SUCCESS);
    {
        VABufferID seq[3] = {b_pic, b_sp, b_sd};
        CHECK(vt.vaRenderPicture(&ctx, vc_s, seq, 3) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vc_s) == VA_STATUS_SUCCESS);
    CHECK(drv->counters.pictures_submitted == 1u && hw.last_submit.msg_count == 1u);

    /* Simple P with packed SKIPMB (5 bytes for 9 MBs) and VAMvMode1MvHalfPelBilinear (2 -> HW 1). */
    pic.forward_reference_picture = surfs[0];
    pic.picture_fields.bits.picture_type = 1u;
    pic.mv_fields.bits.mv_mode = VAMvMode1MvHalfPelBilinear;
    pic.bitplane_present.flags.bp_skip_mb = 1u;
    bp[4] = 0x2fu; /* low nibble must be cleared by staging */
    CHECK(vt.vaCreateBuffer(&ctx, vc_s, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &b_pic) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vc_s, VABitPlaneBufferType, 5u, 1, bp, &b_bp) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaBeginPicture(&ctx, vc_s, surfs[1]) == VA_STATUS_SUCCESS);
    {
        VABufferID seq[4] = {b_pic, b_bp, b_sp, b_sd};
        CHECK(vt.vaRenderPicture(&ctx, vc_s, seq, 4) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vc_s) == VA_STATUS_SUCCESS);
    CHECK(drv->counters.pictures_submitted == 2u);
    {
        struct pb_va_context *vc =
            (struct pb_va_context *)PB_VA_LOOKUP(drv, contexts, PB_VA_ID_TAG_CONTEXT, vc_s);
        const uint8_t *staged = (const uint8_t *)vc->vc1_bp_ring[1].cpu;
        CHECK(staged && staged[4] == 0x20u && staged[5] == 0u);
    }

    /* 2. Main I + P + B + BI with range reduction. */
    CHECK(vt.vaCreateConfig(&ctx, VAProfileVC1Main, VAEntrypointVLD, NULL, 0, &cfg_m) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, cfg_m, 48, 48, 0, surfs, 4, &vc_m) == VA_STATUS_SUCCESS);
    memset(&pic, 0, sizeof(pic));
    pic.forward_reference_picture = VA_INVALID_SURFACE;
    pic.backward_reference_picture = VA_INVALID_SURFACE;
    pic.inloop_decoded_picture = VA_INVALID_SURFACE;
    pic.sequence_fields.bits.profile = 1u;
    pic.sequence_fields.bits.rangered = 1u;
    pic.sequence_fields.bits.max_b_frames = 2u;
    pic.coded_width = 48u;
    pic.coded_height = 48u;
    pic.pic_quantizer_fields.bits.pic_quantizer_scale = 8u;
    pic.pic_quantizer_fields.bits.pic_quantizer_type = 1u;
    pic.range_reduction_frame = 1u;
    pic.picture_fields.bits.picture_type = 0u; /* I */
    pic.sequence_fields.bits.multires = 1u;
    pic.picture_resolution_index = 1u;
    CHECK(vt.vaCreateBuffer(&ctx, vc_m, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &b_pic) == VA_STATUS_SUCCESS);
    CHECK(vt.vaBeginPicture(&ctx, vc_m, surfs[0]) == VA_STATUS_SUCCESS);
    {
        VABufferID seq[3] = {b_pic, b_sp, b_sd};
        uint32_t submits = hw.submit_count;
        uint32_t refused = drv->counters.refused_dims;
        CHECK(vt.vaRenderPicture(&ctx, vc_m, seq, 3) == VA_STATUS_SUCCESS);
        CHECK(vt.vaEndPicture(&ctx, vc_m) == VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
        CHECK(hw.submit_count == submits && drv->counters.refused_dims == refused + 1u);
    }
    CHECK(vt.vaDestroyBuffer(&ctx, b_pic) == VA_STATUS_SUCCESS);
    pic.picture_resolution_index = 0u; /* same MULTIRES sequence, full resolution */
    CHECK(vt.vaCreateBuffer(&ctx, vc_m, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &b_pic) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vc_m, VASliceParameterBufferType, sizeof(sp), 1, &sp, &b_sp) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vc_m, VASliceDataBufferType, sizeof(bs), 1, bs, &b_sd) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaBeginPicture(&ctx, vc_m, surfs[0]) == VA_STATUS_SUCCESS);
    {
        VABufferID seq[3] = {b_pic, b_sp, b_sd};
        CHECK(vt.vaRenderPicture(&ctx, vc_m, seq, 3) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vc_m) == VA_STATUS_SUCCESS);

    pic.forward_reference_picture = surfs[0];
    pic.range_reduction_frame = 0u;
    pic.picture_fields.bits.picture_type = 1u; /* P */
    pic.raw_coding.flags.skip_mb = 1u;
    CHECK(vt.vaCreateBuffer(&ctx, vc_m, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &b_pic) == VA_STATUS_SUCCESS);
    CHECK(vt.vaBeginPicture(&ctx, vc_m, surfs[1]) == VA_STATUS_SUCCESS);
    {
        VABufferID seq[3] = {b_pic, b_sp, b_sd};
        CHECK(vt.vaRenderPicture(&ctx, vc_m, seq, 3) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vc_m) == VA_STATUS_SUCCESS);

    pic.backward_reference_picture = surfs[1];
    pic.picture_fields.bits.picture_type = 2u; /* B */
    pic.b_picture_fraction = 0u;
    pic.raw_coding.flags.direct_mb = 1u;
    CHECK(vt.vaCreateBuffer(&ctx, vc_m, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &b_pic) == VA_STATUS_SUCCESS);
    CHECK(vt.vaBeginPicture(&ctx, vc_m, surfs[2]) == VA_STATUS_SUCCESS);
    {
        VABufferID seq[3] = {b_pic, b_sp, b_sd};
        CHECK(vt.vaRenderPicture(&ctx, vc_m, seq, 3) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vc_m) == VA_STATUS_SUCCESS);

    pic.picture_fields.bits.picture_type = 3u; /* BI */
    pic.raw_coding.value = 0u;
    CHECK(vt.vaCreateBuffer(&ctx, vc_m, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &b_pic) == VA_STATUS_SUCCESS);
    CHECK(vt.vaBeginPicture(&ctx, vc_m, surfs[3]) == VA_STATUS_SUCCESS);
    {
        VABufferID seq[3] = {b_pic, b_sp, b_sd};
        CHECK(vt.vaRenderPicture(&ctx, vc_m, seq, 3) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vc_m) == VA_STATUS_SUCCESS);
    CHECK(drv->counters.pictures_submitted == 6u);

    /* 3. Advanced: multi-slice + range map + DQUANT + SKIP (CPU copy, 0 GPU submits) + FLDI. */
    CHECK(vt.vaDestroySurfaces(&ctx, surfs, 4) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateSurfaces(&ctx, 64, 64, VA_RT_FORMAT_YUV420, 4, surfs) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateConfig(&ctx, VAProfileVC1Advanced, VAEntrypointVLD, NULL, 0, &cfg_a) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, cfg_a, 64, 64, 0, surfs, 4, &vc_a) == VA_STATUS_SUCCESS);

    memset(&pic, 0, sizeof(pic));
    pic.forward_reference_picture = VA_INVALID_SURFACE;
    pic.backward_reference_picture = VA_INVALID_SURFACE;
    pic.inloop_decoded_picture = VA_INVALID_SURFACE;
    pic.sequence_fields.bits.profile = 3u;
    pic.sequence_fields.bits.interlace = 1u;
    pic.coded_width = 64u;
    pic.coded_height = 64u;
    pic.entrypoint_fields.bits.loopfilter = 1u;
    pic.range_mapping_fields.bits.luma_flag = 1u;
    pic.range_mapping_fields.bits.luma = 3u;
    pic.range_mapping_fields.bits.chroma_flag = 1u;
    pic.range_mapping_fields.bits.chroma = 2u;
    pic.pic_quantizer_fields.bits.dquant = 1u;
    pic.pic_quantizer_fields.bits.dq_frame = 1u;
    pic.pic_quantizer_fields.bits.dq_profile = 3u;
    pic.pic_quantizer_fields.bits.alt_pic_quantizer = 5u;
    pic.pic_quantizer_fields.bits.pic_quantizer_scale = 4u;
    pic.pic_quantizer_fields.bits.pic_quantizer_type = 1u;
    pic.picture_fields.bits.picture_type = 0u; /* I, progressive 2-slice */
    CHECK(vt.vaCreateBuffer(&ctx, vc_a, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &b_pic) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vc_a, VASliceDataBufferType, sizeof(bs), 1, bs, &b_sd) ==
          VA_STATUS_SUCCESS);
    {
        VASliceParameterBufferVC1 sps[2];
        memset(sps, 0, sizeof(sps));
        sps[0].slice_data_size = 32u;
        sps[0].slice_data_offset = 0u;
        sps[0].slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
        sps[0].macroblock_offset = 8u;
        sps[0].slice_vertical_position = 0u;
        sps[1].slice_data_size = 32u;
        sps[1].slice_data_offset = 32u;
        sps[1].slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
        sps[1].macroblock_offset = 8u;
        sps[1].slice_vertical_position = 2u;
        CHECK(vt.vaCreateBuffer(&ctx, vc_a, VASliceParameterBufferType, sizeof(sps[0]), 2, sps,
                                &b_sp) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[0]) == VA_STATUS_SUCCESS);
    {
        VABufferID seq[3] = {b_pic, b_sp, b_sd};
        CHECK(vt.vaRenderPicture(&ctx, vc_a, seq, 3) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_SUCCESS);
    CHECK(drv->counters.pictures_submitted == 7u && hw.last_submit.msg_count == 2u);
    /* The second slice reloads the picture's VLC selection only after another context's job:
     * one CONDITIONAL_SKIP SAME_CONTEXT body in the picture, the first slice's load is plain. */
    {
        uint32_t skips = 0u;
        for (uint32_t w_i = 0; w_i < hw.last_cmd_size / 4u; ++w_i)
            skips += (rd32(hw.last_cmdbuf + w_i * 4u) & 0xfff00000u) ==
                     (MSVDX_CMD_CONDITIONAL_SKIP | (MSVDX_SKIP_SAME_CONTEXT << 20));
        CHECK(skips == 1u);
    }

    /* Skipped frame (type=4): copies anchor pixels & colocated BO with 0 GPU submits. */
    {
        struct pb_va_surface *s0 = pb_va_lookup_surface(drv, surfs[0]);
        struct pb_va_surface *s1 = pb_va_lookup_surface(drv, surfs[1]);
        struct pb_va_bo old;
        uint32_t target_seq;
        CHECK(s0 && s1 && s0->bo.cpu && s1->bo.cpu);
        target_seq = s1->submit_seq;
        CHECK(s0->colocated_bo.cpu && s0->colocated_bo.size > 4096u);
        hw.bo_wait_lock = &drv->lock;
        memset(s0->bo.cpu, 0x3cu, s0->bo.size);
        memset(s0->colocated_bo.cpu, 0x2bu, s0->colocated_bo.size);
        memset(s1->bo.cpu, 0x78u, s1->bo.size);
        s0->vc1_tff = 1u;
        s1->vc1_tff = 0u;
        pic.forward_reference_picture = surfs[0];
        pic.picture_fields.bits.picture_type = 4u;
        CHECK(vt.vaCreateBuffer(&ctx, vc_a, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                                &b_pic) == VA_STATUS_SUCCESS);
        /* A target can be a live GPU reference without a direct decode in flight. */
        CHECK(!s1->submitted && s0->submitted);
        {
            const VAStatus expected[] = {VA_STATUS_ERROR_TIMEDOUT, VA_STATUS_ERROR_DECODING_ERROR,
                                         VA_STATUS_ERROR_DECODING_ERROR,
                                         VA_STATUS_ERROR_DECODING_ERROR};
            uint32_t live = hw.live_bos, refused = drv->counters.refused_op;
            for (unsigned pass = 0; pass < sizeof(expected) / sizeof(expected[0]); ++pass) {
                hw.bo_wait_rc = pass == 0u ? 1 : pass == 1u ? -EIO : 0;
                hw.wait_rc = pass == 2u ? -EIO : 0;
                hw.info.fw_ready = pass != 3u;
                CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[1]) == VA_STATUS_SUCCESS);
                CHECK(vt.vaRenderPicture(&ctx, vc_a, &b_pic, 1) == VA_STATUS_SUCCESS);
                CHECK(vt.vaEndPicture(&ctx, vc_a) == expected[pass]);
                CHECK(s0->submitted && !s1->submitted && s1->submit_seq == target_seq &&
                      !s1->colocated_bo.handle && hw.live_bos == live && s1->vc1_tff == 0u);
                CHECK(hw.last_bo_wait_count == 3u && hw.last_bo_wait[0].handle == s0->bo.handle &&
                      !hw.last_bo_wait[0].write && hw.last_bo_wait[1].handle == s1->bo.handle &&
                      hw.last_bo_wait[1].write &&
                      hw.last_bo_wait[2].handle == s0->colocated_bo.handle &&
                      !hw.last_bo_wait[2].write);
                for (uint32_t i = 0; i < s1->bo.size; ++i)
                    CHECK(((const uint8_t *)s1->bo.cpu)[i] == 0x78u);
            }
            CHECK(drv->counters.refused_op == refused + 4u);
            hw.info.fw_ready = true;
        }
        for (unsigned pass = 0; pass < 2u; ++pass) {
            uint32_t live, refused = drv->counters.refused_op;
            if (pass == 1u) {
                CHECK(mock_bo_alloc(&hw, 11, 4096u, true, &s1->colocated_bo));
                memset(s1->colocated_bo.cpu, 0x6du, s1->colocated_bo.size);
            }
            old = s1->colocated_bo;
            live = hw.live_bos;
            CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[1]) == VA_STATUS_SUCCESS);
            CHECK(vt.vaRenderPicture(&ctx, vc_a, &b_pic, 1) == VA_STATUS_SUCCESS);
            hw.fail_alloc = true;
            CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_ERROR_ALLOCATION_FAILED);
            hw.fail_alloc = false;
            CHECK(drv->counters.refused_op == refused + 1u && hw.live_bos == live);
            CHECK(s1->colocated_bo.handle == old.handle && s1->colocated_bo.cpu == old.cpu);
            if (old.cpu)
                for (uint32_t i = 0; i < old.size; ++i)
                    CHECK(((const uint8_t *)old.cpu)[i] == 0x6du);
            for (uint32_t i = 0; i < s1->bo.size; ++i)
                CHECK(((const uint8_t *)s1->bo.cpu)[i] == 0x78u);
            CHECK(s1->vc1_tff == 0u && s1->submit_seq == target_seq);
        }
        CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[1]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaRenderPicture(&ctx, vc_a, &b_pic, 1) == VA_STATUS_SUCCESS);
        CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_SUCCESS);
        CHECK(drv->counters.pictures_submitted == 7u);
        CHECK(hw.last_bo_wait_count == 4u && hw.last_bo_wait[3].handle == old.handle &&
              hw.last_bo_wait[3].write);
        CHECK(s1->vc1_tff == 1u && s1->submit_seq == target_seq + 1u &&
              !memcmp(s1->bo.cpu, s0->bo.cpu, s0->bo.size));
        CHECK(s1->colocated_bo.handle != old.handle &&
              !memcmp(s1->colocated_bo.cpu, s0->colocated_bo.cpu, s0->colocated_bo.size));
        CHECK(drv->counters.vc1_skip_cpu == 1u && !drv->counters.vc1_skip_2d);

        /* With the 2D route: one 2D job copies the planes (surface views) and the
         * co-located parameters (the co-located BOs' views, kept with them), with no CPU wait and
         * the lock never held across one. The target's fence is the job's; the forward
         * picture's fence joins the target's parts, so a failed forward decode fails the
         * skipped picture too. */
        {
            const uint32_t waits = hw.bo_waits, transfers = hw.transfers, views = hw.views_live;
            CHECK(drv->skip_2d_off); /* latched by the transport without 2D ops above */
            mock_enable_2d(&drv->ops);
            drv->skip_2d_off = false;
            memset(s0->bo.cpu, 0x5au, s0->bo.size);
            memset(s0->colocated_bo.cpu, 0x4bu, s0->colocated_bo.size);
            memset(s1->bo.cpu, 0x78u, s1->bo.size);
            s0->submitted = true;
            CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[1]) == VA_STATUS_SUCCESS);
            CHECK(vt.vaRenderPicture(&ctx, vc_a, &b_pic, 1) == VA_STATUS_SUCCESS);
            CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_SUCCESS);
            CHECK(hw.copies_2d == 1u && hw.bo_waits == waits && hw.transfers == transfers + 1u);
            CHECK(hw.last_copy.width == s1->stride && hw.last_copy.x == 0u &&
                  hw.last_copy.height * s1->stride == s1->chroma_offset &&
                  hw.last_copy.linear_rows * PB_VA_COPY_2D_LINEAR_STRIDE == s0->colocated_bo.size);
            CHECK(hw.views_live == views + 4u); /* both surfaces' and both co-located BOs' */
            CHECK(s1->submitted && s0->submitted && s1->part_count == 1u &&
                  drv->counters.vc1_skip_2d == 1u);
            CHECK(!memcmp(s1->bo.cpu, s0->bo.cpu, s0->bo.size) &&
                  !memcmp(s1->colocated_bo.cpu, s0->colocated_bo.cpu, s0->colocated_bo.size));
            /* A part fence not yet signalled when the last one is (another engine's): sync
             * waits for it too, its own error then counted. */
            {
                const uint32_t calls = hw.wait_calls;
                hw.pending_once = s1->part_syncobjs[0];
                CHECK(vt.vaSyncSurface(&ctx, surfs[1]) == VA_STATUS_SUCCESS);
                CHECK(hw.wait_calls == calls + 4u && !hw.pending_once);
            }
            /* Again (a run of skipped pictures): the views are reused, no second view of a BO
             * (the kernel refuses one, EBUSY), still the 2D route. */
            s0->submitted = true;
            CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[1]) == VA_STATUS_SUCCESS);
            CHECK(vt.vaRenderPicture(&ctx, vc_a, &b_pic, 1) == VA_STATUS_SUCCESS);
            CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_SUCCESS);
            CHECK(hw.copies_2d == 2u && hw.views_live == views + 4u &&
                  drv->counters.vc1_skip_2d == 2u);
            /* vaSyncSurface2's limit covers both waits: the part's gets what the last fence's
             * 600 ms left of 1 s. */
            {
                uint64_t (*const clock)(void *) = drv->ops.clock_ns;
                drv->ops.clock_ns = hw_clock;
                hw.wait_cost_ns = UINT64_C(600000000);
                hw.pending_once = s1->part_syncobjs[0];
                CHECK(vt.vaSyncSurface2(&ctx, surfs[1], UINT64_C(1000000000)) == VA_STATUS_SUCCESS);
                CHECK(!hw.pending_once && hw.last_wait_ns == UINT64_C(400000000));
                hw.wait_cost_ns = 0u;
                drv->ops.clock_ns = clock;
            }
            /* The forward picture's decode fails. Two waiters of the skipped picture: the second
             * one's whole sync runs while the first waits without the lock. Both get the error, and
             * so does every later sync of it. Also when the surface holds a later, good picture
             * before the first one returns, and when that picture was settled too, or the failed
             * one never was. */
            hw.fence_err[s0->syncobj] = -EIO;
            for (unsigned k = 0; k < 4; k++) {
                VAStatus (*const during[4])(VADriverContextP, VASurfaceID) = {
                    vt.vaSyncSurface, sync_then_next, sync_then_next_synced, next_unsynced};
                s0->submitted = true;
                CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[1]) == VA_STATUS_SUCCESS);
                CHECK(vt.vaRenderPicture(&ctx, vc_a, &b_pic, 1) == VA_STATUS_SUCCESS);
                CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_SUCCESS);
                hw.sync_during_wait.ctx = &ctx;
                hw.sync_during_wait.sync = during[k];
                hw.sync_during_wait.surface = surfs[1];
                hw.sync_during_wait.syncobj = s1->syncobj;
                hw.sync_during_wait.status = VA_STATUS_SUCCESS;
                CHECK(vt.vaSyncSurface(&ctx, surfs[1]) == VA_STATUS_ERROR_DECODING_ERROR);
                CHECK(!hw.sync_during_wait.syncobj &&
                      hw.sync_during_wait.status == VA_STATUS_ERROR_DECODING_ERROR);
                CHECK(s1->last_failed == !k &&
                      vt.vaSyncSurface(&ctx, surfs[1]) ==
                          (k ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_DECODING_ERROR));
            }
            hw.fence_err[s0->syncobj] = 0;
            /* A forward picture that stopped part way (its fence fine): the skip fails too. */
            s0->submitted = true, s0->picture_incomplete = true, s0->last_failed = false;
            CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[1]) == VA_STATUS_SUCCESS);
            CHECK(vt.vaRenderPicture(&ctx, vc_a, &b_pic, 1) == VA_STATUS_SUCCESS);
            CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_SUCCESS);
            CHECK(vt.vaSyncSurface(&ctx, surfs[1]) == VA_STATUS_ERROR_DECODING_ERROR);
            s0->picture_incomplete = false;
            /* The target's earlier picture, never synced, is synced before the copy (the 2D
             * job is not ordered against MSVDX after a failed decode): its error is
             * seen, not replaced by the copy's fence. */
            {
                const uint32_t syncs = hw.wait_calls, copies = hw.copies_2d;
                s1->submitted = true, s1->picture_incomplete = false, s1->last_failed = false;
                CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[1]) == VA_STATUS_SUCCESS);
                CHECK(vt.vaRenderPicture(&ctx, vc_a, &b_pic, 1) == VA_STATUS_SUCCESS);
                CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_SUCCESS);
                CHECK(hw.wait_calls > syncs && hw.copies_2d == copies + 1u);
                CHECK(vt.vaSyncSurface(&ctx, surfs[1]) == VA_STATUS_SUCCESS);
            }
            /* The surface is destroyed during the wait for a picture whose earlier part failed. */
            {
                VASurfaceID gone;
                struct pb_va_surface *g;
                CHECK(vt.vaCreateSurfaces(&ctx, (int)s1->width, (int)s1->height,
                                          VA_RT_FORMAT_YUV420, 1, &gone) == VA_STATUS_SUCCESS);
                g = pb_va_lookup_surface(drv, gone);
                CHECK(g && !pb_va_surface_add_part(drv, g, g->syncobj));
                ++g->submit_seq;
                g->submitted = true;
                hw.fence_err[g->part_syncobjs[0]] = -EIO;
                hw.sync_during_wait.sync = destroy_during_wait;
                hw.sync_during_wait.surface = gone;
                hw.sync_during_wait.syncobj = g->syncobj;
                CHECK(vt.vaSyncSurface(&ctx, gone) == VA_STATUS_ERROR_DECODING_ERROR);
                CHECK(!hw.sync_during_wait.syncobj && !pb_va_lookup_surface(drv, gone));
                memset(hw.fence_err, 0, sizeof(hw.fence_err));
            }
            CHECK(drv->counters.vc1_skip_cpu == 1u && drv->counters.vc1_skip_2d == 8u);
        }
        /* Aliased skip target == forward must be refused. */
        CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[0]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaRenderPicture(&ctx, vc_a, &b_pic, 1) == VA_STATUS_SUCCESS);
        CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_ERROR_INVALID_SURFACE);
    }

    /* FLDI I/P pair (fcm=2, 1st field I ptype=0, 2nd field P ptype=3 with fwd=INVALID). */
    pic.forward_reference_picture = VA_INVALID_SURFACE;
    pic.picture_fields.bits.frame_coding_mode = 2u;
    pic.picture_fields.bits.top_field_first = 1u;
    pic.picture_fields.bits.is_first_field = 1u;
    pic.picture_fields.bits.picture_type = 0u;
    CHECK(vt.vaCreateBuffer(&ctx, vc_a, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &b_pic) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateBuffer(&ctx, vc_a, VASliceParameterBufferType, sizeof(sp), 1, &sp, &b_sp) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[2]) == VA_STATUS_SUCCESS);
    {
        VABufferID seq[3] = {b_pic, b_sp, b_sd};
        CHECK(vt.vaRenderPicture(&ctx, vc_a, seq, 3) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_SUCCESS);
    /* FLDI first field must record vc1_tff immediately so 2nd-field P reads it. */
    CHECK(pb_va_lookup_surface(drv, surfs[2])->vc1_tff == 1u);
    pic.picture_fields.bits.is_first_field = 0u;
    pic.picture_fields.bits.picture_type = 3u; /* P field referencing 1st field of surfs[2] */
    pic.mv_fields.bits.mv_mode = VAMvModeIntensityCompensation;
    pic.luma_scale = 20u;
    pic.luma_shift = 10u;
    CHECK(vt.vaCreateBuffer(&ctx, vc_a, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                            &b_pic) == VA_STATUS_SUCCESS);
    CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[2]) == VA_STATUS_SUCCESS);
    {
        VABufferID seq[3] = {b_pic, b_sp, b_sd};
        CHECK(vt.vaRenderPicture(&ctx, vc_a, seq, 3) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_SUCCESS);
    CHECK(drv->counters.pictures_submitted == 9u);

    /* FLDI 2nd-field P with forward_reference_picture=0 (legacy libavcodec NULL
     * surface ID) falls back to self; progressive P with 0 is still refused. */
    {
        VAPictureParameterBufferVC1 fldi0 = pic;
        uint32_t r0 = drv->counters.refused_op;
        fldi0.forward_reference_picture = 0u;
        CHECK(vt.vaCreateBuffer(&ctx, vc_a, VAPictureParameterBufferType, sizeof(fldi0), 1, &fldi0,
                                &b_pic) == VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[2]) == VA_STATUS_SUCCESS);
        {
            VABufferID seq[3] = {b_pic, b_sp, b_sd};
            CHECK(vt.vaRenderPicture(&ctx, vc_a, seq, 3) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_SUCCESS);
        CHECK(drv->counters.pictures_submitted == 10u);

        fldi0.picture_fields.bits.frame_coding_mode = 0u;
        fldi0.picture_fields.bits.is_first_field = 1u;
        fldi0.picture_fields.bits.picture_type = 1u;
        CHECK(vt.vaCreateBuffer(&ctx, vc_a, VAPictureParameterBufferType, sizeof(fldi0), 1, &fldi0,
                                &b_pic) == VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[1]) == VA_STATUS_SUCCESS);
        {
            VABufferID seq[3] = {b_pic, b_sp, b_sd};
            CHECK(vt.vaRenderPicture(&ctx, vc_a, seq, 3) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_ERROR_INVALID_SURFACE);
        CHECK(drv->counters.refused_op == r0 + 1u);
    }

    /* Bounds and refusal-counter checks: invalid mv_mode, mv_mode2, icf, slice_vertical_position,
     * and mismatched sequence profile on picture_type=4 all refuse with refused_op++ and
     * VA_STATUS_ERROR_INVALID_PARAMETER (not ALLOCATION_FAILED). */
    {
        VAPictureParameterBufferVC1 bad;
        VASliceParameterBufferVC1 bad_sp = sp;
        uint32_t r0 = drv->counters.refused_op;

        bad = pic;
        bad.mv_fields.bits.mv_mode = 5u;
        CHECK(vt.vaCreateBuffer(&ctx, vc_a, VAPictureParameterBufferType, sizeof(bad), 1, &bad,
                                &b_pic) == VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[2]) == VA_STATUS_SUCCESS);
        {
            VABufferID seq[3] = {b_pic, b_sp, b_sd};
            CHECK(vt.vaRenderPicture(&ctx, vc_a, seq, 3) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_ERROR_INVALID_PARAMETER);
        CHECK(drv->counters.refused_op == r0 + 1u);

        bad = pic;
        bad.mv_fields.bits.mv_mode2 = 4u;
        CHECK(vt.vaCreateBuffer(&ctx, vc_a, VAPictureParameterBufferType, sizeof(bad), 1, &bad,
                                &b_pic) == VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[2]) == VA_STATUS_SUCCESS);
        {
            VABufferID seq[3] = {b_pic, b_sp, b_sd};
            CHECK(vt.vaRenderPicture(&ctx, vc_a, seq, 3) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_ERROR_INVALID_PARAMETER);
        CHECK(drv->counters.refused_op == r0 + 2u);

        bad = pic;
        bad.intensity_compensation_field = 3u;
        CHECK(vt.vaCreateBuffer(&ctx, vc_a, VAPictureParameterBufferType, sizeof(bad), 1, &bad,
                                &b_pic) == VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[2]) == VA_STATUS_SUCCESS);
        {
            VABufferID seq[3] = {b_pic, b_sp, b_sd};
            CHECK(vt.vaRenderPicture(&ctx, vc_a, seq, 3) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_ERROR_INVALID_PARAMETER);
        CHECK(drv->counters.refused_op == r0 + 3u);

        /* Bad slice_vertical_position returns INVALID_PARAMETER (not ALLOCATION_FAILED). */
        bad_sp.slice_vertical_position = 99u;
        CHECK(vt.vaCreateBuffer(&ctx, vc_a, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                                &b_pic) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vc_a, VASliceParameterBufferType, sizeof(bad_sp), 1, &bad_sp,
                                &b_sp) == VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[2]) == VA_STATUS_SUCCESS);
        {
            VABufferID seq[3] = {b_pic, b_sp, b_sd};
            CHECK(vt.vaRenderPicture(&ctx, vc_a, seq, 3) == VA_STATUS_SUCCESS);
        }
        CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_ERROR_INVALID_PARAMETER);
        CHECK(drv->counters.refused_op == r0 + 4u);

        /* Mismatched sequence profile on skipped picture_type=4 is NOT treated as a valid skip. */
        bad = pic;
        bad.sequence_fields.bits.profile = 0u; /* Simple on Advanced context */
        bad.picture_fields.bits.frame_coding_mode = 0u;
        bad.picture_fields.bits.picture_type = 4u;
        bad.forward_reference_picture = surfs[0];
        CHECK(vt.vaCreateBuffer(&ctx, vc_a, VAPictureParameterBufferType, sizeof(bad), 1, &bad,
                                &b_pic) == VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vc_a, surfs[1]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaRenderPicture(&ctx, vc_a, &b_pic, 1) == VA_STATUS_SUCCESS);
        CHECK(vt.vaEndPicture(&ctx, vc_a) == VA_STATUS_ERROR_INVALID_PARAMETER);
        CHECK(drv->counters.refused_op == r0 + 5u);
    }

    CHECK(vt.vaDestroyContext(&ctx, vc_a) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroyContext(&ctx, vc_m) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroyContext(&ctx, vc_s) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroyConfig(&ctx, cfg_a) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroyConfig(&ctx, cfg_m) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroyConfig(&ctx, cfg_s) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroySurfaces(&ctx, surfs, 4) == VA_STATUS_SUCCESS);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* Intensity compensation of a frame P picture as FFmpeg signals it (MVMODE =
 * intensity compensation, the INTCOMP flag clear, which it sets only for
 * interlaced frame pictures) reaches the hardware: MODE_CONFIG[1:0] = 3 and the
 * LUMSCALE1/LUMSHIFT1 word. The B pictures after that P apply the same mapping
 * to their forward reference; after a P without it, a skipped P (a copy, no
 * submission) and an I, they do not. */
static void test_vc1_intensity_comp(void)
{
    static const struct {
        uint8_t ptype; /* VA: 0 I, 1 P, 2 B, 4 skipped P */
        bool ic;
        unsigned target, fwd, bwd;
        uint32_t want_ic; /* the VC1SLICE01 word; 0 with MODE_CONFIG[1:0] 0 */
        uint8_t fcm;      /* VA: 1 interlaced frame, Advanced only */
    } steps[] = {
        {0u, false, 0u, 3u, 3u, 0u, 0u},
        {1u, true, 1u, 0u, 3u, (30u << 6) | 19u, 0u},
        {2u, false, 2u, 0u, 1u, (30u << 6) | 19u, 0u},
        {2u, false, 2u, 0u, 1u, (30u << 6) | 19u, 0u},
        {1u, false, 0u, 1u, 3u, 0u, 0u},
        {2u, false, 2u, 1u, 0u, 0u, 0u},
        {1u, true, 1u, 0u, 3u, (31u << 6) | 22u, 0u},
        {0u, false, 0u, 3u, 3u, 0u, 0u},
        {2u, false, 2u, 1u, 0u, 0u, 0u},
        {1u, true, 1u, 0u, 3u, (29u << 6) | 17u, 0u},
        {4u, false, 2u, 1u, 3u, 0u, 0u},
        {2u, false, 0u, 1u, 2u, 0u, 0u},
        {1u, true, 1u, 0u, 3u, (28u << 6) | 21u, 1u},
        {2u, false, 2u, 0u, 1u, (28u << 6) | 21u, 1u},
        {1u, false, 0u, 1u, 3u, 0u, 1u},
    };
    static const VAProfile profiles[] = {VAProfileVC1Main, VAProfileVC1Advanced};
    struct mock_hw hw = {0};
    struct VADriverVTable vt = {0};
    struct VADriverContext ctx = {.vtable = &vt};
    VASurfaceID surfs[3];
    uint8_t bs[64] = {0};
    VASliceParameterBufferVC1 sp = {
        .slice_data_size = sizeof(bs),
        .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
        .macroblock_offset = 16u,
    };

    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_VC1;
    hw.next_va = 0x60000000u;
    struct pb_va_ops ops = make_ops(&hw);
    CHECK(pb_va_init_with_ops(&ctx, 11, &ops) == VA_STATUS_SUCCESS);
    hw.bo_wait_lock = &((struct pb_va_driver *)ctx.pDriverData)->lock; /* the skipped P's wait */
    CHECK(vt.vaCreateSurfaces(&ctx, 64, 64, VA_RT_FORMAT_YUV420, 3, surfs) == VA_STATUS_SUCCESS);
    for (unsigned k = 0; k < 2u; ++k) {
        VAConfigID cfg;
        VAContextID vc;
        CHECK(vt.vaCreateConfig(&ctx, profiles[k], VAEntrypointVLD, NULL, 0, &cfg) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateContext(&ctx, cfg, 64, 64, 0, surfs, 3, &vc) == VA_STATUS_SUCCESS);
        for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
            VAPictureParameterBufferVC1 pic = {0};
            VABufferID bufs[3];
            const uint8_t *chunk;
            uint32_t mode_ic;

            if (steps[i].fcm && !k)
                continue;
            pic.forward_reference_picture =
                steps[i].fwd < 3u ? surfs[steps[i].fwd] : VA_INVALID_SURFACE;
            pic.backward_reference_picture =
                steps[i].bwd < 3u ? surfs[steps[i].bwd] : VA_INVALID_SURFACE;
            pic.inloop_decoded_picture = VA_INVALID_SURFACE;
            pic.sequence_fields.bits.profile = k ? 3u : 1u;
            pic.coded_width = 64u;
            pic.coded_height = 64u;
            pic.picture_fields.bits.picture_type = steps[i].ptype & 7u;
            pic.pic_quantizer_fields.bits.pic_quantizer_scale = 4u;
            pic.pic_quantizer_fields.bits.pic_quantizer_type = 1u;
            pic.b_picture_fraction = 1u;
            pic.sequence_fields.bits.interlace = steps[i].fcm & 1u;
            pic.picture_fields.bits.frame_coding_mode = steps[i].fcm & 7u;
            /* INTCOMP is an interlaced frame picture's; a client may leave it set elsewhere. */
            pic.picture_fields.bits.intensity_compensation = !steps[i].fcm || steps[i].ic;
            if (steps[i].ic) {
                pic.mv_fields.bits.mv_mode =
                    steps[i].fcm ? VAMvMode1Mv : VAMvModeIntensityCompensation;
                pic.mv_fields.bits.mv_mode2 = VAMvMode1Mv;
                pic.luma_scale = (uint8_t)(steps[i].want_ic & 0x3fu);
                pic.luma_shift = (uint8_t)(steps[i].want_ic >> 6);
            } else {
                pic.mv_fields.bits.mv_mode = VAMvMode1Mv;
            }
            CHECK(vt.vaCreateBuffer(&ctx, vc, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                                    &bufs[0]) == VA_STATUS_SUCCESS);
            CHECK(vt.vaCreateBuffer(&ctx, vc, VASliceParameterBufferType, sizeof(sp), 1, &sp,
                                    &bufs[1]) == VA_STATUS_SUCCESS);
            CHECK(vt.vaCreateBuffer(&ctx, vc, VASliceDataBufferType, sizeof(bs), 1, bs, &bufs[2]) ==
                  VA_STATUS_SUCCESS);
            CHECK(vt.vaBeginPicture(&ctx, vc, surfs[steps[i].target]) == VA_STATUS_SUCCESS);
            CHECK(vt.vaRenderPicture(&ctx, vc, bufs, 3) == VA_STATUS_SUCCESS);
            CHECK(vt.vaEndPicture(&ctx, vc) == VA_STATUS_SUCCESS);
            if (steps[i].ptype == 4u)
                continue;
            chunk = cmd_find(&hw, MSVDX_BE_CMD_REG(MSVDX_CMDS_MC_CACHE_CFG));
            CHECK(rd32(chunk + 4u) == steps[i].want_ic);
            chunk = cmd_find(&hw, MSVDX_BE_CMD_REG(MSVDX_CMDS_SLICE_PARAMS));
            mode_ic = (rd32(chunk) >> 17) & 3u;
            CHECK(mode_ic == (steps[i].want_ic ? 3u : 0u));
        }
        CHECK(vt.vaDestroyContext(&ctx, vc) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroyConfig(&ctx, cfg) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaDestroySurfaces(&ctx, surfs, 3) == VA_STATUS_SUCCESS);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* vc1-interlaced-360p output frames 46 and 47 (Dell): the first field of a B field pair
 * compensates the forward anchor's fields through MODE_CONFIG[1:0] and VC1SLICE01 with the
 * parameters the anchor's P field applied (top and bottom separately), PREV_INT_COMP off; the
 * second field keeps MODE_CONFIG[1:0] at 0. A frame P or a skipped P is a new anchor: the pair
 * after it takes none of that compensation. ONE_PAIR passes the bottom field's parameters alone as
 * the first pair with a zero second one. */
static void test_vc1_field_b_ic(uint32_t bottom, uint8_t icf, bool one_pair)
{
    static const struct {
        uint8_t fcm;   /* VA: 0 progressive frame, 2 field pair */
        uint8_t ptype; /* field pair: 0 I/I, 3 P/P, 4 B/B; frame: 1 P, 4 skipped P */
        bool first, ic;
        unsigned target, fwd, bwd;
        bool want_ic; /* of a B pair: its forward anchor's fields are compensated */
    } steps[] = {
        {2u, 0u, true, false, 0u, 3u, 3u, false},
        {2u, 0u, false, false, 0u, 3u, 3u, false},
        {2u, 3u, true, true, 1u, 0u, 3u, false},
        {2u, 3u, false, false, 1u, 0u, 3u, false},
        {2u, 4u, true, false, 2u, 0u, 1u, true},
        {2u, 4u, false, false, 2u, 0u, 1u, true},
        {0u, 1u, true, false, 0u, 1u, 3u, false},
        {2u, 4u, true, false, 2u, 1u, 0u, false},
        {2u, 4u, false, false, 2u, 1u, 0u, false},
        {2u, 3u, true, true, 1u, 0u, 3u, false},
        {2u, 3u, false, false, 1u, 0u, 3u, false},
        {0u, 4u, true, false, 0u, 1u, 3u, false},
        {2u, 4u, true, false, 2u, 1u, 0u, false},
        {2u, 4u, false, false, 2u, 1u, 0u, false},
        /* A second field compensates its own frame's first: gone two anchors later. */
        {2u, 3u, true, false, 1u, 0u, 3u, false},
        {2u, 3u, false, true, 1u, 0u, 3u, false},
        {0u, 1u, true, false, 0u, 1u, 3u, false},
        {0u, 1u, true, false, 1u, 0u, 3u, false},
        {2u, 4u, true, false, 2u, 0u, 1u, false},
        {2u, 4u, false, false, 2u, 0u, 1u, false},
    };
    const uint32_t top = icf == 2u ? 32u : (31u << 6) | 18u;
    struct mock_hw hw = {0};
    struct VADriverVTable vt = {0};
    struct VADriverContext ctx = {.vtable = &vt};
    VASurfaceID surfs[3];
    VAConfigID cfg;
    VAContextID vc;
    uint8_t bs[64] = {0};
    VASliceParameterBufferVC1 sp = {
        .slice_data_size = sizeof(bs),
        .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
        .macroblock_offset = 16u,
    };

    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_VC1;
    hw.next_va = 0x60000000u;
    struct pb_va_ops ops = make_ops(&hw);
    CHECK(pb_va_init_with_ops(&ctx, 11, &ops) == VA_STATUS_SUCCESS);
    hw.bo_wait_lock = &((struct pb_va_driver *)ctx.pDriverData)->lock; /* the skipped P's wait */
    CHECK(vt.vaCreateSurfaces(&ctx, 64, 64, VA_RT_FORMAT_YUV420, 3, surfs) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateConfig(&ctx, VAProfileVC1Advanced, VAEntrypointVLD, NULL, 0, &cfg) ==
          VA_STATUS_SUCCESS);
    for (unsigned k = 0; k < 2u; ++k) {
        CHECK(vt.vaCreateContext(&ctx, cfg, 64, 64, 0, surfs, 3, &vc) == VA_STATUS_SUCCESS);
        for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
            VAPictureParameterBufferVC1 pic = {0};
            VABufferID bufs[3];
            const uint8_t *chunk;
            uint32_t slice_params;

            pic.forward_reference_picture =
                steps[i].fwd < 3u ? surfs[steps[i].fwd] : VA_INVALID_SURFACE;
            pic.backward_reference_picture =
                steps[i].bwd < 3u ? surfs[steps[i].bwd] : VA_INVALID_SURFACE;
            pic.inloop_decoded_picture = VA_INVALID_SURFACE;
            pic.sequence_fields.bits.profile = 3u;
            pic.sequence_fields.bits.interlace = 1u;
            pic.coded_width = 64u;
            pic.coded_height = 64u;
            pic.picture_fields.bits.picture_type = steps[i].ptype & 7u;
            pic.picture_fields.bits.frame_coding_mode = steps[i].fcm & 3u;
            pic.picture_fields.bits.top_field_first = (k ? 0u : 1u) & 1u;
            pic.picture_fields.bits.is_first_field = steps[i].first ? 1u : 0u;
            pic.pic_quantizer_fields.bits.pic_quantizer_scale = 4u;
            pic.pic_quantizer_fields.bits.pic_quantizer_type = 1u;
            pic.b_picture_fraction = 1u;
            pic.reference_fields.bits.num_reference_pictures = 1u;
            pic.picture_fields.bits.intensity_compensation = 1u; /* left from an earlier one */
            if (steps[i].ic) {
                const uint32_t pair1 = one_pair ? bottom : top, pair2 = one_pair ? 0u : bottom;
                pic.mv_fields.bits.mv_mode = VAMvModeIntensityCompensation;
                pic.mv_fields.bits.mv_mode2 = VAMvMode1Mv;
                pic.intensity_compensation_field = icf;
                pic.luma_scale = (uint8_t)(pair1 & 0x3fu);
                pic.luma_shift = (uint8_t)(pair1 >> 6);
                pic.luma_scale2 = (uint8_t)(pair2 & 0x3fu);
                pic.luma_shift2 = (uint8_t)(pair2 >> 6);
            } else {
                pic.mv_fields.bits.mv_mode = VAMvMode1Mv;
            }
            CHECK(vt.vaCreateBuffer(&ctx, vc, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                                    &bufs[0]) == VA_STATUS_SUCCESS);
            CHECK(vt.vaCreateBuffer(&ctx, vc, VASliceParameterBufferType, sizeof(sp), 1, &sp,
                                    &bufs[1]) == VA_STATUS_SUCCESS);
            CHECK(vt.vaCreateBuffer(&ctx, vc, VASliceDataBufferType, sizeof(bs), 1, bs, &bufs[2]) ==
                  VA_STATUS_SUCCESS);
            CHECK(vt.vaBeginPicture(&ctx, vc, surfs[steps[i].target]) == VA_STATUS_SUCCESS);
            CHECK(vt.vaRenderPicture(&ctx, vc, bufs, 3) == VA_STATUS_SUCCESS);
            CHECK(vt.vaEndPicture(&ctx, vc) == VA_STATUS_SUCCESS);
            if (steps[i].fcm != 2u || steps[i].ptype != 4u)
                continue;
            chunk = cmd_find(&hw, MSVDX_BE_CMD_REG(MSVDX_CMDS_SLICE_PARAMS));
            slice_params = rd32(chunk);
            chunk = cmd_find(&hw, MSVDX_BE_CMD_REG(MSVDX_CMDS_MC_CACHE_CFG));
            if (!steps[i].want_ic) {
                CHECK(((slice_params >> 17) & 3u) == 0u && ((slice_params >> 24) & 15u) == 0u);
                CHECK(rd32(chunk + 4u) == 0u);
            } else if (steps[i].first) {
                CHECK(((slice_params >> 17) & 3u) == (icf == 2u ? 2u : 3u) &&
                      ((slice_params >> 26) & 3u) == 0u);
                CHECK(rd32(chunk + 4u) == ((bottom << 12) | (icf == 2u ? 0u : top)));
            } else {
                CHECK(((slice_params >> 17) & 3u) == 0u);
            }
        }
        CHECK(vt.vaDestroyContext(&ctx, vc) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaDestroyConfig(&ctx, cfg) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroySurfaces(&ctx, surfs, 3) == VA_STATUS_SUCCESS);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

static void test_vc1_condover(void)
{
    enum overflags { NO_OVERFLAGS, PACKED_OVERFLAGS, RAW_OVERFLAGS };
    static const struct {
        VAProfile profile;
        uint8_t sequence_profile, ptype, pquant, cond;
        bool overlap;
        enum overflags overflags;
        uint8_t want_hw;
    } cases[] = {
        {VAProfileVC1Advanced, 3u, 0u, 4u, 0u, true, NO_OVERFLAGS, 0u},
        {VAProfileVC1Advanced, 3u, 0u, 4u, 1u, true, NO_OVERFLAGS, 2u},
        {VAProfileVC1Advanced, 3u, 0u, 4u, 2u, true, PACKED_OVERFLAGS, 3u},
        {VAProfileVC1Advanced, 3u, 0u, 4u, 2u, true, RAW_OVERFLAGS, 3u},
        {VAProfileVC1Advanced, 3u, 0u, 4u, 2u, true, NO_OVERFLAGS, 2u},     /* Legacy ALL */
        {VAProfileVC1Advanced, 3u, 0u, 4u, 3u, true, PACKED_OVERFLAGS, 3u}, /* Legacy SELECT */
        {VAProfileVC1Advanced, 3u, 1u, 4u, 2u, true, NO_OVERFLAGS, 0u},     /* Stale P condition */
        {VAProfileVC1Advanced, 3u, 1u, 10u, 0u, true, NO_OVERFLAGS, 2u},
        {VAProfileVC1Advanced, 3u, 2u, 9u, 0u, true, NO_OVERFLAGS, 0u},
        {VAProfileVC1Advanced, 3u, 3u, 8u, 1u, true, NO_OVERFLAGS, 2u},
        {VAProfileVC1Advanced, 3u, 0u, 9u, 0u, false, NO_OVERFLAGS, 0u},
        {VAProfileVC1Simple, 0u, 0u, 8u, 0u, true, NO_OVERFLAGS, 0u},
        {VAProfileVC1Simple, 0u, 0u, 9u, 0u, true, NO_OVERFLAGS, 2u},
        {VAProfileVC1Main, 1u, 0u, 8u, 0u, true, NO_OVERFLAGS, 0u},
        {VAProfileVC1Main, 1u, 0u, 9u, 0u, true, NO_OVERFLAGS, 2u},
    };
    struct mock_hw hw = {0};
    struct VADriverVTable vt = {0};
    struct VADriverContext ctx = {.vtable = &vt};
    VASurfaceID surfs[3];
    uint8_t bs[64] = {0};
    uint8_t bp[8];
    VASliceParameterBufferVC1 sp = {
        .slice_data_size = sizeof(bs),
        .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
        .macroblock_offset = 16u,
    };
    unsigned i;

    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_VC1;
    hw.next_va = 0x60000000u;
    struct pb_va_ops ops = make_ops(&hw);
    CHECK(pb_va_init_with_ops(&ctx, 11, &ops) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateSurfaces(&ctx, 64, 64, VA_RT_FORMAT_YUV420, 3, surfs) == VA_STATUS_SUCCESS);
    memset(bp, 0x44, sizeof(bp));

    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        VAConfigID cfg;
        VAContextID vc;
        VAPictureParameterBufferVC1 pic = {0};
        VABufferID bufs[4];
        struct msvdx_message msg;
        unsigned offset;
        bool packed = cases[i].overflags == PACKED_OVERFLAGS;
        bool saw_fe_pps1 = false;

        CHECK(vt.vaCreateConfig(&ctx, cases[i].profile, VAEntrypointVLD, NULL, 0, &cfg) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateContext(&ctx, cfg, 64, 64, 0, surfs, 3, &vc) == VA_STATUS_SUCCESS);
        pic.forward_reference_picture = VA_INVALID_SURFACE;
        pic.backward_reference_picture = VA_INVALID_SURFACE;
        pic.inloop_decoded_picture = VA_INVALID_SURFACE;
        pic.sequence_fields.bits.profile = cases[i].sequence_profile & 3u;
        pic.sequence_fields.bits.overlap = cases[i].overlap;
        pic.coded_width = 64u;
        pic.coded_height = 64u;
        pic.fast_uvmc_flag = 1u;
        pic.picture_fields.bits.picture_type = cases[i].ptype & 7u;
        pic.pic_quantizer_fields.bits.pic_quantizer_scale = cases[i].pquant & 31u;
        pic.pic_quantizer_fields.bits.pic_quantizer_type = 1u;
        pic.conditional_overlap_flag = cases[i].cond;
        pic.bitplane_present.flags.bp_overflags = packed;
        pic.raw_coding.flags.overflags = cases[i].overflags == RAW_OVERFLAGS;
        if (cases[i].ptype == 1u || cases[i].ptype == 2u)
            pic.forward_reference_picture = surfs[0];
        if (cases[i].ptype == 2u)
            pic.backward_reference_picture = surfs[1];

        CHECK(vt.vaCreateBuffer(&ctx, vc, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                                &bufs[0]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vc, VASliceParameterBufferType, sizeof(sp), 1, &sp,
                                &bufs[1]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vc, VASliceDataBufferType, sizeof(bs), 1, bs, &bufs[2]) ==
              VA_STATUS_SUCCESS);
        if (packed)
            CHECK(vt.vaCreateBuffer(&ctx, vc, VABitPlaneBufferType, sizeof(bp), 1, bp, &bufs[3]) ==
                  VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vc, surfs[2]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaRenderPicture(&ctx, vc, bufs, packed ? 4 : 3) == VA_STATUS_SUCCESS);
        CHECK(vt.vaEndPicture(&ctx, vc) == VA_STATUS_SUCCESS);

        CHECK(msvdx_message_decode(hw.last_cmdbuf + hw.last_submit.msg_offset, MSVDX_RENDER_BYTES,
                                   MSVDX_HOST_TO_MTX, &msg) == MSVDX_OK);
        CHECK(((msg.payload.render.operating_mode >> 8) & 3u) == cases[i].want_hw);
        CHECK(!!(msg.payload.render.flags & MSVDX_RENDER_FLAG_VC1_BITPLANE) == packed);
        for (offset = 0; offset + 8u <= msg.payload.render.buffer_size; offset += 4u) {
            if (rd32(hw.last_cmdbuf + offset) == MSVDX_FE_VEC_REG(MSVDX_VEC_VC1_FE_PPS1)) {
                CHECK(((rd32(hw.last_cmdbuf + offset + 4u) >> 2) & 3u) == cases[i].want_hw);
                saw_fe_pps1 = true;
                break;
            }
        }
        CHECK(saw_fe_pps1);
        CHECK(vt.vaDestroyContext(&ctx, vc) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroyConfig(&ctx, cfg) == VA_STATUS_SUCCESS);
    }
    CHECK(vt.vaDestroySurfaces(&ctx, surfs, 3) == VA_STATUS_SUCCESS);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* vaPutSurface on X11 (va_x11.c) over a mock X transport and a mock 3D draw. */
struct mock_x11 {
    uint32_t width, height, depth, screen_width, screen_height;
    bool gone; /* the window was destroyed: geometry and requests fail */
    bool fail_present;
    uint32_t next_xid;
    uint32_t live_pixmaps, live_queues;
    uint32_t pixmaps[16]; /* the live ones' ids, live_pixmaps of them */
    uint32_t presented[64];
    uint32_t present_count;
    uint32_t idle_queue[64]; /* pixmaps whose IdleNotify is pending */
    uint32_t idle_count;
    uint32_t blocking_waits;
    uint32_t geometry_calls; /* round trips: one per ring and per ConfigureNotify */
    uint32_t geometry_ms;    /* how long each takes (the trace's buckets) */
    bool configure_pending;
    bool auto_release; /* a blocking wait releases the oldest presented pixmap (a vblank) */
    uint32_t last_pitch, last_depth, last_w, last_h;
    int16_t last_x, last_y;
    uint32_t last_update_count;
    struct pb_va_rect last_update;
};

struct mock_draw {
    uint32_t calls, bob_calls, bob_checks, scanout_allocs, target_allocs, released;
    struct pb_va_draw last;
    struct pb_va_bob_draw last_bob;
    struct pb_va_rect clip[PB_VA_PRESENT_MAX_CLIPS];
    int rc, bob_rc, bob_check_rc;
    bool bob_fail_early; /* draw_bob fails before it creates its state */
};

static struct mock_x11 mx;
static struct mock_draw md;

#define MOCK_ROOT 0x1d0u

static bool mx_geometry(void *user, void *dpy, uint32_t drawable, uint32_t *w, uint32_t *h,
                        uint32_t *depth, uint32_t *root, uint32_t *sw, uint32_t *sh)
{
    (void)user, (void)dpy, (void)drawable;
    mx.geometry_calls++;
    if (mx.geometry_ms) {
        const struct timespec t = {0, (long)mx.geometry_ms * 1000000L};
        nanosleep(&t, NULL);
    }
    if (mx.gone)
        return false;
    *w = mx.width, *h = mx.height, *depth = mx.depth, *sw = mx.screen_width, *sh = mx.screen_height;
    *root = MOCK_ROOT;
    return true;
}

static void *mx_watch(void *user, void *dpy, uint32_t window)
{
    (void)user, (void)dpy;
    if (mx.gone)
        return NULL;
    mx.live_queues++;
    return (void *)(uintptr_t)window;
}

static void mx_unwatch(void *user, void *dpy, uint32_t window, void *queue)
{
    (void)user, (void)dpy, (void)window;
    CHECK(queue != NULL);
    mx.live_queues--;
}

static uint32_t mx_pixmap_from_fd(void *user, void *dpy, uint32_t window, int fd, uint32_t w,
                                  uint32_t h, uint32_t pitch, uint32_t depth)
{
    (void)user, (void)dpy, (void)window, (void)fd;
    if (mx.gone)
        return 0;
    CHECK(w && h && pitch >= w * 4u && pitch % 128u == 0u);
    mx.last_pitch = pitch, mx.last_depth = depth, mx.last_w = w, mx.last_h = h;
    const uint32_t pixmap = 0x100u + ++mx.next_xid;
    CHECK(mx.live_pixmaps < sizeof(mx.pixmaps) / sizeof(mx.pixmaps[0]));
    mx.pixmaps[mx.live_pixmaps++] = pixmap;
    return pixmap;
}

static bool mxv_shows(uint32_t window);
static bool mxv_reads(uint32_t pixmap);

static void mx_free_pixmap(void *user, void *dpy, uint32_t pixmap)
{
    uint32_t i = 0;
    (void)user, (void)dpy;
    CHECK(!mxv_reads(pixmap));
    while (i < mx.live_pixmaps && mx.pixmaps[i] != pixmap)
        ++i;
    CHECK(i < mx.live_pixmaps); /* created and not freed yet */
    mx.pixmaps[i] = mx.pixmaps[--mx.live_pixmaps];
}

static bool mx_present(void *user, void *dpy, uint32_t window, uint32_t pixmap, int16_t x,
                       int16_t y, uint32_t serial, const struct pb_va_rect *update,
                       uint32_t update_count)
{
    (void)user, (void)dpy, (void)serial;
    /* The PBS1 contract: a sender that draws into the plane's window stops the port first, or
     * the drawn frame covers the key and the plane stays unseen behind it. */
    CHECK(!mxv_shows(window));
    mx.last_x = x, mx.last_y = y;
    mx.last_update_count = update_count;
    if (update_count)
        mx.last_update = update[0];
    if (mx.gone || mx.fail_present)
        return false;
    mx.presented[mx.present_count++ % 64u] = pixmap;
    return true;
}

static int mx_next_event(void *user, void *dpy, void *queue, bool block, uint32_t *pixmap,
                         uint32_t *w, uint32_t *h)
{
    (void)user, (void)dpy, (void)queue;
    if (mx.gone)
        return -1;
    if (mx.configure_pending) {
        mx.configure_pending = false;
        *w = mx.width, *h = mx.height;
        return 2;
    }
    if (block)
        mx.blocking_waits++;
    if (!mx.idle_count && block && mx.auto_release)
        mx.idle_queue[mx.idle_count++] = mx.presented[(mx.present_count - 3u) % 64u];
    if (!mx.idle_count) {
        CHECK(!block); /* a blocking wait with nothing to deliver would hang */
        return 0;
    }
    *pixmap = mx.idle_queue[0];
    memmove(mx.idle_queue, mx.idle_queue + 1, --mx.idle_count * sizeof(mx.idle_queue[0]));
    return 1;
}

/* The overlay path: the Xv overlay adaptor's answers (the DDX's), the kernel's display pins
 * and a clock. A test drives the pins: a BO the plane read stays pinned until the test or a
 * blocking wait (release_on_wait: the replacing load is done) releases it. */
#define MOCK_PORT 0x77u
#define MOCK_GC 0x88u
struct mock_xv {
    int open_rc; /* 0 found, -1 no PBS1 adaptor */
    int grab_rc; /* 0 grabbed, 1 another client's, -1 no reply */
    uint32_t opens, closes, stops, puts, grabs, ungrabs;
    bool grabbed, plane_on;
    uint32_t plane_window; /* the window the plane shows, 0 none */
    /* The next puts' X error codes (the DDX's, or anything else the server may answer: -1 a
     * failed connection); then Success. */
    int answers[8];
    uint32_t answer_count;
    bool translucent; /* _NET_WM_WINDOW_OPACITY below opaque */
    uint32_t opacity_reads;
    uint32_t hidden; /* a window that is gone or unmapped, 0 none */
    uint32_t viewable_checks;
    struct poulsback_pbs1 last;
    uint32_t last_width, last_height, last_window;
    struct pb_va_rect last_src, last_dst;
    uint32_t pinned[8], pinned_count;
    bool release_on_wait;
    int wait_error; /* nonzero: every display wait answers this (no answer about the pin) */
    uint32_t checks, waits;
    uint64_t now, last_timeout;
    uint32_t seq, wait_seq, submit_seq;
    pthread_mutex_t *lock;    /* the driver's: free during every blocking wait and put */
    void (*during_put)(void); /* another thread's calls while a put's round trip runs */
};
static struct mock_xv mxv;

static int mxv_open(void *user, void *dpy, uint32_t window, uint32_t root, uint32_t *port,
                    uint32_t *gc)
{
    (void)user, (void)dpy;
    CHECK(window && root == MOCK_ROOT);
    mxv.opens++;
    if (mxv.open_rc)
        return mxv.open_rc;
    *port = MOCK_PORT, *gc = MOCK_GC;
    return 0;
}

/* One grab per X connection: a second GrabPort of the same client would succeed in the server
 * and hide a missing ungrab, so the mock refuses it. */
static int mxv_grab(void *user, void *dpy, uint32_t port, bool grab)
{
    (void)user, (void)dpy;
    CHECK(port == MOCK_PORT);
    if (!grab) {
        CHECK(mxv.grabbed && !mxv.plane_on); /* stopped first */
        mxv.ungrabs++;
        mxv.grabbed = false;
        return 0;
    }
    mxv.grabs++;
    if (mxv.grab_rc)
        return mxv.grab_rc;
    CHECK(!mxv.grabbed);
    mxv.grabbed = true;
    return 0;
}

static bool mxv_shows(uint32_t window)
{
    return mxv.plane_on && mxv.plane_window == window;
}

static bool mxv_reads(uint32_t pixmap)
{
    return mxv.plane_on && mxv.last.pixmap == pixmap;
}

static bool mxv_viewable(void *user, void *dpy, uint32_t window)
{
    (void)user, (void)dpy;
    CHECK(window);
    mxv.viewable_checks++;
    return window != mxv.hidden;
}

static bool mxv_opaque(void *user, void *dpy, uint32_t window)
{
    (void)user, (void)dpy;
    CHECK(window);
    mxv.opacity_reads++;
    return !mxv.translucent;
}

static int mxv_put(void *user, void *dpy, uint32_t port, uint32_t gc, uint32_t window,
                   const struct poulsback_pbs1 *image, uint32_t width, uint32_t height,
                   const struct pb_va_rect *src, const struct pb_va_rect *dst)
{
    (void)user, (void)dpy;
    CHECK(mxv.grabbed && port == MOCK_PORT && gc == MOCK_GC);
    /* What ProcXvPutImage refuses before the DDX sees the put (BadValue for an image over the
     * adaptor's size, a source outside it): never sent. */
    CHECK(width <= POULSBACK_PBS1_MAX_WIDTH && height <= POULSBACK_PBS1_MAX_HEIGHT && src->x >= 0 &&
          src->y >= 0 && (uint64_t)src->x + src->width <= width &&
          (uint64_t)src->y + src->height <= height);
    CHECK(pthread_mutex_trylock(mxv.lock) == 0); /* the round trip runs without the lock */
    pthread_mutex_unlock(mxv.lock);
    if (mxv.during_put) {
        void (*hook)(void) = mxv.during_put;
        mxv.during_put = NULL;
        hook();
    }
    mxv.puts++;
    mxv.last = *image, mxv.last_width = width, mxv.last_height = height;
    mxv.last_window = window, mxv.last_src = *src, mxv.last_dst = *dst;
    int err = 0;
    if (mxv.answer_count) {
        err = mxv.answers[0];
        memmove(mxv.answers, mxv.answers + 1, --mxv.answer_count * sizeof(mxv.answers[0]));
    }
    /* The plane moves to WINDOW only from no window or a stopped one (a put to another window
     * would leave the first one's key bare), or from a hidden one. */
    CHECK(!mxv.plane_on || mxv.plane_window == window || mxv.plane_window == mxv.hidden);
    mxv.plane_on = err == POULSBACK_PBS1_SHOWN; /* the DDX turns the plane off on a refusal */
    mxv.plane_window = mxv.plane_on ? window : 0u;
    return err;
}

static void mxv_stop(void *user, void *dpy, uint32_t port, uint32_t window)
{
    (void)user, (void)dpy;
    CHECK(port == MOCK_PORT && window && mxv.grabbed);
    mxv.stops++;
    mxv.plane_on = false;
    mxv.plane_window = 0;
}

static void mxv_close(void *user, void *dpy, uint32_t gc)
{
    (void)user, (void)dpy;
    CHECK(gc == MOCK_GC);
    mxv.closes++;
}

static void mxv_pin(uint32_t handle)
{
    mxv.pinned[mxv.pinned_count++] = handle;
}

static bool mxv_unpin(uint32_t handle)
{
    for (uint32_t i = 0; i < mxv.pinned_count; i++)
        if (mxv.pinned[i] == handle) {
            mxv.pinned[i] = mxv.pinned[--mxv.pinned_count];
            return true;
        }
    return false;
}

static int mo_display_wait(void *user, int drm_fd, uint32_t handle, uint64_t timeout_ns)
{
    (void)user, (void)drm_fd;
    bool pinned = false;
    for (uint32_t i = 0; i < mxv.pinned_count; i++)
        pinned |= mxv.pinned[i] == handle;
    if (!timeout_ns) {
        mxv.checks++;
        return mxv.wait_error ? mxv.wait_error : pinned;
    }
    CHECK(pthread_mutex_trylock(mxv.lock) == 0); /* the driver's lock is dropped */
    pthread_mutex_unlock(mxv.lock);
    mxv.waits++;
    mxv.wait_seq = ++mxv.seq;
    mxv.last_timeout = timeout_ns;
    if (mxv.wait_error)
        return mxv.wait_error;
    if (pinned && mxv.release_on_wait) {
        mxv_unpin(handle);
        mxv.now += 16000000u;
        return 0;
    }
    mxv.now += pinned ? timeout_ns : 0u;
    return pinned;
}

static uint64_t mo_clock(void *user)
{
    (void)user;
    return mxv.now;
}

static const struct pb_va_x11_ops mock_x11_ops = {
    .geometry = mx_geometry,
    .watch = mx_watch,
    .unwatch = mx_unwatch,
    .pixmap_from_fd = mx_pixmap_from_fd,
    .free_pixmap = mx_free_pixmap,
    .present = mx_present,
    .next_event = mx_next_event,
    .xv_open = mxv_open,
    .xv_grab = mxv_grab,
    .xv_put = mxv_put,
    .xv_stop = mxv_stop,
    .xv_close = mxv_close,
    .opaque = mxv_opaque,
    .viewable = mxv_viewable,
};

/* The production X transport is the xcb one (va_x11_xcb.c, not in the host build). */
const struct pb_va_x11_ops *pb_va_x11_xcb_ops(void)
{
    return &mock_x11_ops;
}

static bool md_alloc_target(void *user, int drm_fd, uint32_t size, bool scanout,
                            struct pb_va_bo *out)
{
    md.target_allocs++;
    md.scanout_allocs += scanout;
    return mock_bo_alloc(user, drm_fd, size, scanout, out);
}

static int md_draw(void *user, int drm_fd, void **state, const struct pb_va_draw *d)
{
    (void)user, (void)drm_fd;
    if (!*state)
        *state = &md; /* the draw's own state, released once at vaTerminate */
    md.calls++;
    md.last = *d;
    CHECK(d->clip_count >= 1u && d->clip_count <= PB_VA_PRESENT_MAX_CLIPS);
    memcpy(md.clip, d->clip, d->clip_count * sizeof(d->clip[0]));
    md.last.clip = md.clip;
    return md.rc;
}

static void md_release(void *user, void *state)
{
    (void)user;
    CHECK(state == &md);
    md.released++;
}

static int md_draw_bob(void *user, int drm_fd, void **state, const struct pb_va_bob_draw *b)
{
    (void)user, (void)drm_fd;
    md.bob_calls++;
    md.last_bob = *b;
    if (md.bob_fail_early)
        return md.bob_rc;
    if (!*state)
        *state = &md;
    CHECK(*state == &md);
    return md.bob_rc;
}

static int md_draw_bob_check(void *user, void *state, bool wait)
{
    (void)user;
    CHECK(!wait);
    if (state)
        CHECK(state == &md);
    md.bob_checks++;
    return md.bob_check_rc;
}

static void release_oldest(void)
{
    mx.idle_queue[mx.idle_count++] = mx.presented[(mx.present_count - 3u) % 64u];
}

static void test_x11_put_surface(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID surf = VA_INVALID_SURFACE;
    struct pb_va_driver *drv;
    const uint32_t win = 0x400001u;

    memset(&hw, 0, sizeof(hw));
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_MPEG2;
    hw.next_va = UINT32_C(0x60000000);
    hw.export_fd = 42;
    ops = make_ops(&hw);
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;

    /* No draw op (the DRM transport) or a DRM display: refused. */
    CHECK(pb_va_init_with_ops(&ctx, 7, &ops) == VA_STATUS_SUCCESS);
    drv = (struct pb_va_driver *)ctx.pDriverData;
    CHECK(vt.vaCreateSurfaces(&ctx, 320, 240, VA_RT_FORMAT_YUV420, 1, &surf) == VA_STATUS_SUCCESS);
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 320, 240, NULL,
                          0, 0) == VA_STATUS_ERROR_UNIMPLEMENTED);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);

    ops.bo_alloc_target = md_alloc_target;
    ops.draw_nv12 = md_draw;
    ops.draw_release = md_release;
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    memset(&mx, 0, sizeof(mx));
    memset(&md, 0, sizeof(md));
    mx.width = 640, mx.height = 480, mx.depth = 24, mx.screen_width = 1024, mx.screen_height = 600;
    CHECK(pb_va_init_with_ops(&ctx, 7, &ops) == VA_STATUS_SUCCESS);
    drv = (struct pb_va_driver *)ctx.pDriverData;
    drv->x11 = &mock_x11_ops; /* what the X11 entry point sets (display_type X11) */
    drv->x11_dpy = (void *)&mx;
    CHECK(vt.vaCreateSurfaces(&ctx, 320, 240, VA_RT_FORMAT_YUV420, 1, &surf) == VA_STATUS_SUCCESS);
    struct pb_va_surface *s = pb_va_lookup_surface(drv, surf);

    /* No clip rectangles (mpv): one quad, the whole destination; scaled 320x240 -> 640x480. */
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 640, 480, NULL,
                          0, 0) == VA_STATUS_SUCCESS);
    CHECK(md.calls == 1u && md.last.clip_count == 1u && md.last.clip[0].width == 640u &&
          md.last.clip[0].height == 480u && md.last.src.width == 320u && !md.last.bt709 &&
          md.last.linear && mx.last_update_count == 0u && md.last.covered);
    CHECK(md.last.src_handle == s->bo.handle && md.last.src_stride == s->stride &&
          md.last.chroma_offset == s->chroma_offset && md.last.dst_pitch == 2560u);
    CHECK(mx.last_pitch == 2560u && mx.last_depth == 24u && md.scanout_allocs == 0u);
    CHECK(mx.present_count == 1u && drv->present.frames == 1u && mx.live_queues == 1u);
    CHECK(mx.geometry_calls == 1u);

    /* Ring: three buffers, reused only after IdleNotify; the fourth frame waits for one. */
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 640, 480, NULL,
                          0, VA_SRC_BT709) == VA_STATUS_SUCCESS &&
          md.last.bt709);
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 640, 480, NULL,
                          0, 0) == VA_STATUS_SUCCESS);
    CHECK(md.target_allocs == 3u && mx.live_pixmaps == 3u);
    CHECK(mx.presented[0] != mx.presented[1] && mx.presented[1] != mx.presented[2]);
    release_oldest();
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 640, 480, NULL,
                          0, 0) == VA_STATUS_SUCCESS);
    CHECK(md.target_allocs == 3u && mx.presented[3] == mx.presented[0]);
    /* An IdleNotify already queued is taken without waiting. */
    release_oldest();
    const uint32_t waits = drv->present.waits;
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 640, 480, NULL,
                          0, 0) == VA_STATUS_SUCCESS);
    CHECK(drv->present.waits == waits && mx.presented[4] == mx.presented[1]);
    /* All three busy and nothing idle: the frame blocks until the server releases one. */
    mx.auto_release = true;
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 640, 480, NULL,
                          0, 0) == VA_STATUS_SUCCESS);
    CHECK(drv->present.waits == waits + 1u && mx.blocking_waits == 1u &&
          mx.presented[5] == mx.presented[2]);
    mx.auto_release = false;
    /* The window's and the screen's sizes come once per ring, then only after a ConfigureNotify. */
    CHECK(mx.geometry_calls == 1u);

    /* Clip rectangles cut the destination; outside ones are dropped; fully clipped draws nothing. */
    VARectangle clips[3] = {{0, 0, 100, 100}, {600, 400, 100, 100}, {700, 0, 10, 10}};
    release_oldest();
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 640, 480, clips,
                          3, 0) == VA_STATUS_SUCCESS);
    CHECK(md.last.clip_count == 2u && md.clip[1].x == 600 && md.clip[1].width == 40u &&
          md.clip[1].height == 80u && !md.last.covered);
    /* Present shows only the clip rectangles (its update region), in buffer coordinates. */
    CHECK(mx.last_update_count == 2u && mx.last_update.width == 100u);
    const uint32_t calls = md.calls;
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 640, 480,
                          &clips[2], 1, 0) == VA_STATUS_SUCCESS &&
          md.calls == calls);

    /* Refusals: fields, a source outside the surface, a destination outside the window, depth 32. */
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 640, 480, NULL,
                          0, VA_TOP_FIELD) == VA_STATUS_ERROR_FLAG_NOT_SUPPORTED);
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 321, 240, 0, 0, 640, 480, NULL,
                          0, 0) == VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 1, 0, 640, 480, NULL,
                          0, 0) == VA_STATUS_ERROR_INVALID_PARAMETER);
    mx.depth = 32; /* a window's depth is fixed at its creation: a new window */
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)0x400003u, 0, 0, 320, 240, 0, 0, 640, 480,
                          NULL, 0, 0) == VA_STATUS_ERROR_INVALID_IMAGE_FORMAT);
    mx.depth = 24;
    CHECK(mx.live_queues == 1u); /* a refused frame opens no ring (and evicts none) */

    /* Resize to the screen: a new ring of SCANOUT buffers at the display's pitch; the old
     * buffers are freed as their IdleNotify arrives, not before. */
    const uint32_t before = mx.live_pixmaps;
    mx.width = 1024, mx.height = 600, mx.configure_pending = true;
    release_oldest();
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 1024, 600, NULL,
                          0, 0) == VA_STATUS_SUCCESS);
    CHECK(drv->present.resizes == 1u && md.scanout_allocs == 1u && md.last.dst_pitch == 4096u);
    const uint32_t queried = mx.geometry_calls;
    CHECK(mx.live_pixmaps == before); /* one freed idle, one new; two retired still busy */
    for (uint32_t i = 0; i < 2u; i++)
        mx.idle_queue[mx.idle_count++] = mx.presented[(mx.present_count - 3u + i) % 64u];
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 1024, 600, NULL,
                          0, 0) == VA_STATUS_SUCCESS);
    CHECK(mx.live_pixmaps == 2u && drv->rings[0].retired_count == 0u);
    CHECK(mx.geometry_calls == queried && drv->rings[0].scanout);
    /* A RandR change: the window keeps its size, the screen grows. Its ConfigureNotify re-reads
     * the screen's size too, so the next buffers are no longer screen-sized flips. */
    mx.screen_width = 1280, mx.screen_height = 800, mx.configure_pending = true;
    for (uint32_t i = 0; i < 2u; i++)
        mx.idle_queue[mx.idle_count++] = mx.presented[(mx.present_count - 2u + i) % 64u];
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 1024, 600, NULL,
                          0, 0) == VA_STATUS_SUCCESS);
    CHECK(mx.geometry_calls == queried + 1u && !drv->rings[0].scanout &&
          drv->present.resizes == 2u);
    mx.screen_width = 1024, mx.screen_height = 600;
    /* The client grows its window and puts at the new size before its ConfigureNotify is read:
     * a destination outside the ring's sizes reads them again instead of refusing. */
    mx.width = 1024, mx.height = 700;
    for (uint32_t i = 0; i < 3u; i++)
        mx.idle_queue[mx.idle_count++] = mx.presented[(mx.present_count - 3u + i) % 64u];
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 1024, 700, NULL,
                          0, 0) == VA_STATUS_SUCCESS);
    CHECK(mx.geometry_calls == queried + 2u && drv->rings[0].win_height == 700u);
    mx.width = 1024, mx.height = 600, mx.configure_pending = true;

    /* The window is destroyed mid-stream: an error to the caller, the ring is closed. */
    mx.gone = true;
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 1024, 600, NULL,
                          0, 0) == VA_STATUS_ERROR_INVALID_SURFACE);
    mx.gone = false;
    mx.fail_present = true;
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 1024, 600, NULL,
                          0, 0) == VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(mx.live_queues == 0u && mx.live_pixmaps == 0u);
    mx.fail_present = false;

    /* A draw failure reports an error and shows nothing. */
    md.rc = -EIO;
    const uint32_t shown = mx.present_count;
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 1024, 600, NULL,
                          0, 0) == VA_STATUS_ERROR_OPERATION_FAILED &&
          mx.present_count == shown);
    md.rc = 0;

    /* A 1:1 put at an offset in a second window: a buffer of the destination's size shown at
     * the destination's origin, sampled at texel centres. */
    const uint32_t win2 = 0x400002u;
    mx.width = 640, mx.height = 480;
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win2, 0, 0, 320, 240, 10, 20, 320, 240,
                          NULL, 0, 0) == VA_STATUS_SUCCESS);
    CHECK(!md.last.linear && md.last.dst.x == 0 && md.last.dst_width == 320u &&
          md.last.dst_pitch == 1280u && mx.last_x == 10 && mx.last_y == 20 &&
          md.last.dst_gpu_va != 0u && md.last.src_gpu_va == s->bo.gpu_va);
    VARectangle inner = {50, 60, 20, 10};
    CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win2, 0, 0, 320, 240, 10, 20, 320, 240,
                          &inner, 1, 0) == VA_STATUS_SUCCESS);
    CHECK(md.last.clip_count == 1u && md.clip[0].x == 40 && md.clip[0].y == 40 &&
          mx.last_update_count == 1u && mx.last_update.x == 40 && mx.last_update.y == 40 &&
          mx.last_update.width == 20u && !md.last.covered);
    /* Full replacement (no old colour load) only when one clip rectangle, cut to the
     * destination, is the whole target: a window-sized rectangle over the translated
     * destination, a rectangle one pixel short (a hole) and two halves that only together
     * cover it. */
    struct {
        VARectangle r[2];
        unsigned n;
        bool covered;
    } cover_cases[] = {
        {{{0, 0, 640, 480}}, 1, true},
        {{{10, 20, 320, 240}}, 1, true},
        {{{10, 20, 319, 240}}, 1, false},
        {{{10, 21, 320, 240}}, 1, false},
        {{{10, 20, 160, 240}, {170, 20, 160, 240}}, 2, false},
        {{{10, 20, 320, 240}, {50, 60, 20, 10}}, 2, true},
    };
    for (unsigned i = 0; i < sizeof(cover_cases) / sizeof(cover_cases[0]); i++) {
        for (uint32_t k = 0; k < 3u; k++)
            mx.idle_queue[mx.idle_count++] = mx.presented[(mx.present_count - 3u + k) % 64u];
        CHECK(vt.vaPutSurface(&ctx, surf, (void *)(uintptr_t)win2, 0, 0, 320, 240, 10, 20, 320, 240,
                              cover_cases[i].r, cover_cases[i].n, 0) == VA_STATUS_SUCCESS);
        CHECK(md.last.covered == cover_cases[i].covered && md.last.dst_width == 320u);
    }

    /* vaTerminate frees every ring, pixmap and queue. */
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(mx.live_pixmaps == 0u && mx.live_queues == 0u && md.released == 1u);
}

static void test_x11_put_surface_field_bob(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID s480_id = VA_INVALID_SURFACE, s576_id = VA_INVALID_SURFACE,
                s1080_id = VA_INVALID_SURFACE;
    struct pb_va_driver *drv;
    const uint32_t win = 0x400010u;

    memset(&hw, 0, sizeof(hw));
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_MPEG2;
    hw.next_va = UINT32_C(0x60000000);
    hw.export_fd = 42;
    ops = make_ops(&hw);
    ops.bo_alloc_target = md_alloc_target;
    ops.draw_nv12 = md_draw;
    ops.draw_release = md_release;
    ops.draw_bob = md_draw_bob;
    /* Without draw_bob_check: field flags stay refused and open no ring. */
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    memset(&mx, 0, sizeof(mx));
    memset(&md, 0, sizeof(md));
    mx.width = 720, mx.height = 576, mx.depth = 24, mx.screen_width = 1280, mx.screen_height = 800;
    CHECK(pb_va_init_with_ops(&ctx, 7, &ops) == VA_STATUS_SUCCESS);
    drv = (struct pb_va_driver *)ctx.pDriverData;
    drv->x11 = &mock_x11_ops;
    drv->x11_dpy = (void *)&mx;
    CHECK(vt.vaCreateSurfaces(&ctx, 720, 480, VA_RT_FORMAT_YUV420, 1, &s480_id) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaPutSurface(&ctx, s480_id, (void *)(uintptr_t)win, 0, 0, 720, 480, 0, 0, 720, 480,
                          NULL, 0, VA_TOP_FIELD) == VA_STATUS_ERROR_FLAG_NOT_SUPPORTED);
    CHECK(md.bob_calls == 0u && md.calls == 0u && mx.live_queues == 0u);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);

    /* With both draw_bob and draw_bob_check: TOP/BOTTOM field flags bob into a per-ring scratch
     * NV12 BO, then draw_nv12 displays that scratch BO. */
    ops.draw_bob_check = md_draw_bob_check;
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    memset(&mx, 0, sizeof(mx));
    memset(&md, 0, sizeof(md));
    mx.width = 720, mx.height = 576, mx.depth = 24, mx.screen_width = 1280, mx.screen_height = 800;
    CHECK(pb_va_init_with_ops(&ctx, 7, &ops) == VA_STATUS_SUCCESS);
    drv = (struct pb_va_driver *)ctx.pDriverData;
    drv->x11 = &mock_x11_ops;
    drv->x11_dpy = (void *)&mx;
    CHECK(vt.vaCreateSurfaces(&ctx, 720, 480, VA_RT_FORMAT_YUV420, 1, &s480_id) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateSurfaces(&ctx, 720, 576, VA_RT_FORMAT_YUV420, 1, &s576_id) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateSurfaces(&ctx, 1920, 1080, VA_RT_FORMAT_YUV420, 1, &s1080_id) ==
          VA_STATUS_SUCCESS);
    struct pb_va_surface *s480 = pb_va_lookup_surface(drv, s480_id);
    struct pb_va_surface *s576 = pb_va_lookup_surface(drv, s576_id);
    struct pb_va_surface *s1080 = pb_va_lookup_surface(drv, s1080_id);

    /* VA_TOP_FIELD on 720x480: field 0, source line offset 0, draw_nv12 reads scratch BO. */
    CHECK(vt.vaPutSurface(&ctx, s480_id, (void *)(uintptr_t)win, 0, 0, 720, 480, 0, 0, 720, 480,
                          NULL, 0, VA_TOP_FIELD) == VA_STATUS_SUCCESS);
    CHECK(md.bob_calls == 1u && md.bob_checks == 1u && md.calls == 1u);
    CHECK(md.last_bob.job.field == 0u && !md.last_bob.job.copy &&
          md.last_bob.src_handle == s480->bo.handle && md.last_bob.dst_handle != s480->bo.handle &&
          md.last_bob.dst_size >= s480->bo.size && md.scanout_allocs == 0u);
    CHECK(md.last.src_handle == md.last_bob.dst_handle &&
          md.last.src_gpu_va == md.last_bob.dst_gpu_va && md.last.src_width == 720u &&
          md.last.src_height == 480u && !md.last.linear);
    {
        struct pb_va_bob_plane pl_y, pl_uv;
        CHECK(pb_va_bob_plane(&md.last_bob.job, false, &pl_y) &&
              pb_va_bob_plane(&md.last_bob.job, true, &pl_uv));
        CHECK(pl_y.view_offset == 0u && pl_uv.view_offset == s480->chroma_offset &&
              pl_y.view_pitch == 2u * s480->stride && pl_uv.view_pitch == 2u * s480->stride);
    }
    const uint32_t bob480_handle = md.last_bob.dst_handle;
    const uint32_t allocs_after_top = md.target_allocs; /* 1 slot + 1 scratch bob BO */

    /* VA_BOTTOM_FIELD on same 720x480: field 1 (+stride source line offset), reuses scratch BO. */
    CHECK(vt.vaPutSurface(&ctx, s480_id, (void *)(uintptr_t)win, 0, 0, 720, 480, 0, 0, 720, 480,
                          NULL, 0, VA_BOTTOM_FIELD) == VA_STATUS_SUCCESS);
    CHECK(md.bob_calls == 2u && md.bob_checks == 2u && md.calls == 2u);
    CHECK(md.last_bob.job.field == 1u && !md.last_bob.job.copy &&
          md.last_bob.dst_handle == bob480_handle && md.target_allocs == allocs_after_top + 1u);
    CHECK(md.last.src_handle == bob480_handle);
    {
        struct pb_va_bob_plane pl_y, pl_uv;
        CHECK(pb_va_bob_plane(&md.last_bob.job, false, &pl_y) &&
              pb_va_bob_plane(&md.last_bob.job, true, &pl_uv));
        CHECK(pl_y.view_offset == s480->stride &&
              pl_uv.view_offset == s480->chroma_offset + s480->stride &&
              pl_y.view_pitch == 2u * s480->stride && pl_uv.view_pitch == 2u * s480->stride);
    }

    /* Scratch BO growth (480i -> 576i on same ring): old BO freed, new larger BO allocated. */
    const uint32_t bos_before_grow = hw.live_bos;
    CHECK(vt.vaPutSurface(&ctx, s576_id, (void *)(uintptr_t)win, 0, 0, 720, 576, 0, 0, 720, 576,
                          NULL, 0, VA_BOTTOM_FIELD) == VA_STATUS_SUCCESS);
    CHECK(md.bob_calls == 3u && md.bob_checks == 3u && md.last_bob.job.field == 1u &&
          md.last_bob.dst_handle != bob480_handle && md.last_bob.dst_size >= s576->bo.size &&
          md.last.src_handle == md.last_bob.dst_handle);
    /* Window resize retired 2 busy 720x480 slots and allocated 1 new 720x576 slot; bob BO swapped
     * 1-for-1 (old freed, new allocated), so live_bos rose by exactly 1 (the new present slot). */
    CHECK(hw.live_bos == bos_before_grow + 1u);
    {
        struct pb_va_bob_plane pl_y, pl_uv;
        CHECK(pb_va_bob_plane(&md.last_bob.job, false, &pl_y) &&
              pb_va_bob_plane(&md.last_bob.job, true, &pl_uv));
        CHECK(pl_y.view_offset == s576->stride &&
              pl_uv.view_offset == s576->chroma_offset + s576->stride);
    }
    const uint32_t bob576_handle = md.last_bob.dst_handle;

    /* Unaligned sub-rect crop: whole surface is bobbed, draw_nv12 crops the requested rect. */
    CHECK(vt.vaPutSurface(&ctx, s576_id, (void *)(uintptr_t)win, 3, 5, 320, 240, 0, 0, 720, 576,
                          NULL, 0, VA_TOP_FIELD) == VA_STATUS_SUCCESS);
    CHECK(md.bob_calls == 4u && md.last_bob.dst_handle == bob576_handle &&
          md.last_bob.job.x == 0u && md.last_bob.job.y == 0u && md.last_bob.job.width == 720u &&
          md.last_bob.job.height == 576u && md.last.src.x == 3 && md.last.src.y == 5 &&
          md.last.src.width == 320u && md.last.src.height == 240u && md.last.linear);

    /* Refusals: both field bits set, or input above 720x576; 0 bob/draw calls. */
    const uint32_t bcalls = md.bob_calls, dcalls = md.calls;
    CHECK(vt.vaPutSurface(&ctx, s576_id, (void *)(uintptr_t)win, 0, 0, 720, 576, 0, 0, 720, 576,
                          NULL, 0,
                          VA_TOP_FIELD | VA_BOTTOM_FIELD) == VA_STATUS_ERROR_FLAG_NOT_SUPPORTED);
    CHECK(vt.vaPutSurface(&ctx, s1080_id, (void *)(uintptr_t)win, 0, 0, 1920, 1080, 0, 0, 720, 576,
                          NULL, 0, VA_TOP_FIELD) == VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
    CHECK(md.bob_calls == bcalls && md.calls == dcalls);

    /* Progressive 1080 and 576i bypass bob and read surface BO directly. */
    CHECK(vt.vaPutSurface(&ctx, s1080_id, (void *)(uintptr_t)win, 0, 0, 1920, 1080, 0, 0, 720, 576,
                          NULL, 0, VA_FRAME_PICTURE) == VA_STATUS_SUCCESS);
    CHECK(md.bob_calls == bcalls && md.last.src_handle == s1080->bo.handle);
    release_oldest();
    CHECK(vt.vaPutSurface(&ctx, s576_id, (void *)(uintptr_t)win, 0, 0, 720, 576, 0, 0, 720, 576,
                          NULL, 0, VA_FRAME_PICTURE) == VA_STATUS_SUCCESS);
    CHECK(md.bob_calls == bcalls && md.last.src_handle == s576->bo.handle);

    /* draw_bob failure still runs draw_bob_check (drops pass fences) and presents nothing. */
    release_oldest();
    const uint32_t checks_before = md.bob_checks, shown_before = mx.present_count;
    const uint32_t calls_before = md.calls;
    md.bob_rc = -EIO;
    CHECK(vt.vaPutSurface(&ctx, s576_id, (void *)(uintptr_t)win, 0, 0, 720, 576, 0, 0, 720, 576,
                          NULL, 0, VA_TOP_FIELD) == VA_STATUS_ERROR_OPERATION_FAILED);
    CHECK(md.bob_checks == checks_before + 1u && md.calls == calls_before &&
          mx.present_count == shown_before);
    md.bob_rc = 0, md.bob_check_rc = -EIO;
    CHECK(vt.vaPutSurface(&ctx, s576_id, (void *)(uintptr_t)win, 0, 0, 720, 576, 0, 0, 720, 576,
                          NULL, 0, VA_BOTTOM_FIELD) == VA_STATUS_ERROR_OPERATION_FAILED);
    CHECK(md.bob_checks == checks_before + 2u && md.calls == calls_before &&
          mx.present_count == shown_before);
    md.bob_check_rc = 0;

    /* vaTerminate frees every ring slot and scratch bob BO. */
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(mx.live_pixmaps == 0u && mx.live_queues == 0u && md.released == 1u && hw.live_bos == 0u);
}

/* VA video processing (va_vpp.c) over a mock bob draw and fence import. */
struct mock_vpp {
    VADriverContextP ctx;
    struct pb_va_driver *drv;
    uint32_t calls, released, fences, fence_handle, fence_syncobj;
    int rc, fence_rc, check_rc;
    uint32_t check_waits; /* checks that waited for the passes */
    uint32_t checks;
    bool lock_free;             /* drv->lock was free during the draw */
    VASurfaceID destroy_during; /* destroyed by "another thread" while the draw runs */
    uint32_t live_bos_during;
    uint32_t waits_at_draw; /* the overlay's display waits before the draw */
    struct pb_va_bob_draw last;
};
static struct mock_vpp mv;

static int mv_draw(void *user, int drm_fd, void **state, const struct pb_va_bob_draw *b)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    (void)drm_fd;
    if (!*state)
        *state = &mv;
    CHECK(*state == &mv);
    mv.calls++;
    mv.last = *b;
    mv.waits_at_draw = mxv.waits;
    if (pthread_mutex_trylock(&mv.drv->lock) == 0) {
        mv.lock_free = true;
        pthread_mutex_unlock(&mv.drv->lock);
    }
    if (mv.destroy_during != VA_INVALID_SURFACE) {
        CHECK(mv.ctx->vtable->vaDestroySurfaces(mv.ctx, &mv.destroy_during, 1) ==
              VA_STATUS_SUCCESS);
        mv.live_bos_during = hw->live_bos;
    }
    return mv.rc;
}

static void mv_release(void *user, void *state)
{
    (void)user;
    CHECK(state == &mv);
    mv.released++;
}

static int mv_check(void *user, void *state, bool wait)
{
    (void)user;
    CHECK(state == &mv);
    mv.checks++;
    mv.check_waits += wait;
    return mv.check_rc;
}

static int mv_fence(void *user, int drm_fd, uint32_t handle, uint32_t syncobj)
{
    (void)user, (void)drm_fd;
    mv.fences++;
    mv.fence_handle = handle;
    mv.fence_syncobj = syncobj;
    return mv.fence_rc;
}

/* One pipeline call: PIPE into OUT. */
static VAStatus vpp_call(struct VADriverContext *ctx, VAContextID c, VASurfaceID out,
                         const VAProcPipelineParameterBuffer *pipe, VABufferID *extra)
{
    VABufferID buf;
    VAStatus st;
    CHECK(ctx->vtable->vaCreateBuffer(ctx, c, VAProcPipelineParameterBufferType, sizeof(*pipe), 1,
                                      (void *)pipe, &buf) == VA_STATUS_SUCCESS);
    CHECK(ctx->vtable->vaBeginPicture(ctx, c, out) == VA_STATUS_SUCCESS);
    st = ctx->vtable->vaRenderPicture(ctx, c, extra ? extra : &buf, 1);
    if (st == VA_STATUS_SUCCESS)
        st = ctx->vtable->vaEndPicture(ctx, c);
    else
        CHECK(ctx->vtable->vaEndPicture(ctx, c) != VA_STATUS_SUCCESS);
    CHECK(ctx->vtable->vaDestroyBuffer(ctx, buf) == VA_STATUS_SUCCESS);
    return st;
}

/* A driver over the mock X11 and draw with both bob hooks, for the field-bob edge cases. */
static struct pb_va_driver *field_bob_driver(struct mock_hw *hw, struct pb_va_ops *ops,
                                             struct VADriverContext *ctx, struct VADriverVTable *vt,
                                             uint32_t stride_mask)
{
    memset(hw, 0, sizeof(*hw));
    hw->info.present = true;
    hw->info.fw_ready = true;
    hw->info.chip_id = 0x8108u;
    hw->info.stride_mask = stride_mask;
    hw->info.codec_caps = PB_VA_CAP_MPEG2;
    hw->next_va = UINT32_C(0x60000000);
    hw->export_fd = 42;
    *ops = make_ops(hw);
    ops->bo_alloc_target = md_alloc_target;
    ops->draw_nv12 = md_draw;
    ops->draw_release = md_release;
    ops->draw_bob = md_draw_bob;
    ops->draw_bob_check = md_draw_bob_check;
    memset(ctx, 0, sizeof(*ctx));
    memset(vt, 0, sizeof(*vt));
    ctx->vtable = vt;
    memset(&mx, 0, sizeof(mx));
    memset(&md, 0, sizeof(md));
    mx.width = 720, mx.height = 576, mx.depth = 24, mx.screen_width = 1280, mx.screen_height = 800;
    CHECK(pb_va_init_with_ops(ctx, 7, ops) == VA_STATUS_SUCCESS);
    struct pb_va_driver *drv = (struct pb_va_driver *)ctx->pDriverData;
    drv->x11 = &mock_x11_ops;
    drv->x11_dpy = (void *)&mx;
    return drv;
}

static struct pb_va_present_ring *ring_of(struct pb_va_driver *drv, uint32_t drawable)
{
    for (unsigned i = 0; i < sizeof(drv->rings) / sizeof(drv->rings[0]); i++)
        if (drv->rings[i].in_use && drv->rings[i].drawable == drawable)
            return &drv->rings[i];
    return NULL;
}

/* Field-bob error paths: refusals before any ring opens, draw_bob failing before the draw state
 * exists, and the scratch BO's allocation failing on first use and on growth. */
static void test_x11_put_surface_field_bob_edges(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID s480_id = VA_INVALID_SURFACE, s576_id = VA_INVALID_SURFACE,
                s1080_id = VA_INVALID_SURFACE;
    const uint32_t win = 0x400020u, win2 = 0x400021u;
    struct pb_va_driver *drv = field_bob_driver(&hw, &ops, &ctx, &vt, POULSBO_STRIDES);
    CHECK(vt.vaCreateSurfaces(&ctx, 720, 480, VA_RT_FORMAT_YUV420, 1, &s480_id) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateSurfaces(&ctx, 720, 576, VA_RT_FORMAT_YUV420, 1, &s576_id) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateSurfaces(&ctx, 1920, 1080, VA_RT_FORMAT_YUV420, 1, &s1080_id) ==
          VA_STATUS_SUCCESS);

    /* Both field flags, and a field over 720x576, on a drawable without a ring: refused before
     * any geometry round trip, ring or draw. */
    CHECK(vt.vaPutSurface(&ctx, s576_id, (void *)(uintptr_t)win, 0, 0, 720, 576, 0, 0, 720, 576,
                          NULL, 0,
                          VA_TOP_FIELD | VA_BOTTOM_FIELD) == VA_STATUS_ERROR_FLAG_NOT_SUPPORTED);
    CHECK(vt.vaPutSurface(&ctx, s1080_id, (void *)(uintptr_t)win, 0, 0, 1920, 1080, 0, 0, 720, 576,
                          NULL, 0, VA_TOP_FIELD) == VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
    CHECK(mx.geometry_calls == 0u && mx.live_queues == 0u && md.bob_calls == 0u && md.calls == 0u);

    /* draw_bob fails before it creates the draw state: draw_bob_check still runs, on NULL. */
    md.bob_fail_early = true;
    md.bob_rc = -ENOMEM;
    CHECK(vt.vaPutSurface(&ctx, s480_id, (void *)(uintptr_t)win, 0, 0, 720, 480, 0, 0, 720, 480,
                          NULL, 0, VA_TOP_FIELD) == VA_STATUS_ERROR_OPERATION_FAILED);
    CHECK(drv->draw_state == NULL && md.bob_calls == 1u && md.bob_checks == 1u && md.calls == 0u);
    md.bob_fail_early = false;
    md.bob_rc = 0;
    struct pb_va_present_ring *ring = ring_of(drv, win);
    CHECK(ring && ring->bob_bo.handle &&
          ring->bob_bo.size == pb_va_lookup_surface(drv, s480_id)->bo.size);

    /* Growth to 576i whose allocation fails: the old scratch BO is freed and zeroed, the put
     * fails, and the next put allocates afresh. */
    uint32_t live = hw.live_bos;
    hw.fail_alloc = true;
    CHECK(vt.vaPutSurface(&ctx, s576_id, (void *)(uintptr_t)win, 0, 0, 720, 576, 0, 0, 720, 480,
                          NULL, 0, VA_BOTTOM_FIELD) == VA_STATUS_ERROR_ALLOCATION_FAILED);
    CHECK(ring->bob_bo.handle == 0u && hw.live_bos == live - 1u && md.bob_calls == 1u);
    hw.fail_alloc = false;
    CHECK(vt.vaPutSurface(&ctx, s576_id, (void *)(uintptr_t)win, 0, 0, 720, 576, 0, 0, 720, 480,
                          NULL, 0, VA_BOTTOM_FIELD) == VA_STATUS_SUCCESS);
    CHECK(ring->bob_bo.handle && hw.live_bos == live && md.bob_calls == 2u && md.calls == 1u);

    /* First scratch allocation fails on a ring whose slots all exist: nothing drawn. */
    for (unsigned k = 0; k < 3u; k++)
        CHECK(vt.vaPutSurface(&ctx, s480_id, (void *)(uintptr_t)win2, 0, 0, 720, 480, 0, 0, 720,
                              480, NULL, 0, VA_FRAME_PICTURE) == VA_STATUS_SUCCESS);
    release_oldest();
    struct pb_va_present_ring *ring2 = ring_of(drv, win2);
    CHECK(ring2 && ring2->bob_bo.handle == 0u);
    const uint32_t calls = md.calls;
    hw.fail_alloc = true;
    CHECK(vt.vaPutSurface(&ctx, s480_id, (void *)(uintptr_t)win2, 0, 0, 720, 480, 0, 0, 720, 480,
                          NULL, 0, VA_TOP_FIELD) == VA_STATUS_ERROR_ALLOCATION_FAILED);
    CHECK(ring2->bob_bo.handle == 0u && md.bob_calls == 2u && md.calls == calls);
    hw.fail_alloc = false;
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(mx.live_pixmaps == 0u && mx.live_queues == 0u && hw.live_bos == 0u);

    /* A surface stride over the bob limit (4096-only strides): refused before any ring opens. */
    drv = field_bob_driver(&hw, &ops, &ctx, &vt, POULSBACK_VIDEO_STRIDE_4096);
    CHECK(vt.vaCreateSurfaces(&ctx, 320, 240, VA_RT_FORMAT_YUV420, 1, &s480_id) ==
          VA_STATUS_SUCCESS);
    CHECK(pb_va_lookup_surface(drv, s480_id)->stride > PB_VA_BOB_MAX_STRIDE);
    CHECK(vt.vaPutSurface(&ctx, s480_id, (void *)(uintptr_t)win, 0, 0, 320, 240, 0, 0, 320, 240,
                          NULL, 0, VA_TOP_FIELD) == VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(mx.geometry_calls == 0u && mx.live_queues == 0u && md.bob_calls == 0u && md.calls == 0u);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS && hw.live_bos == 0u);
}

static void test_vpp_bob(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    struct VADriverVTableVPP vpp;
    VAProfile profiles[16];
    VAEntrypoint ep[4];
    VAProcFilterType filters[4];
    VAProcFilterCapDeinterlacing dcaps[4];
    VAProcPipelineCaps pcaps;
    VAConfigID cfg;
    VAContextID vc;
    VASurfaceID s[3], hd[2];
    VABufferID fbuf, mbuf;
    int n = 0;
    unsigned int un;

    memset(&hw, 0, sizeof(hw));
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_MPEG2;
    hw.next_va = UINT32_C(0x60000000);
    hw.export_fd = 42;
    ops = make_ops(&hw);

    /* Without the bob draw: no VAProfileNone, no VPP table. */
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    memset(&vpp, 0, sizeof(vpp));
    ctx.vtable = &vt;
    ctx.vtable_vpp = &vpp;
    CHECK(pb_va_init_with_ops(&ctx, 7, &ops) == VA_STATUS_SUCCESS);
    CHECK(vt.vaQueryConfigProfiles(&ctx, profiles, &n) == VA_STATUS_SUCCESS && n == 2);
    CHECK(vt.vaQueryConfigEntrypoints(&ctx, VAProfileNone, ep, &n) ==
          VA_STATUS_ERROR_UNSUPPORTED_PROFILE);
    CHECK(!vpp.vaQueryVideoProcFilters);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);

    ops.draw_bob = mv_draw;
    ops.draw_release = mv_release;
    ops.bo_fence_to_syncobj = mv_fence;
    ops.draw_bob_check = mv_check;
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    memset(&vpp, 0, sizeof(vpp));
    memset(&mv, 0, sizeof(mv));
    mv.destroy_during = VA_INVALID_SURFACE;
    ctx.vtable = &vt;
    ctx.vtable_vpp = &vpp;
    CHECK(pb_va_init_with_ops(&ctx, 7, &ops) == VA_STATUS_SUCCESS);
    mv.ctx = &ctx;
    mv.drv = (struct pb_va_driver *)ctx.pDriverData;
    CHECK(ctx.max_profiles == 11 && vpp.version == VA_DRIVER_VTABLE_VPP_VERSION);
    CHECK(vt.vaQueryConfigProfiles(&ctx, profiles, &n) == VA_STATUS_SUCCESS && n == 3 &&
          profiles[2] == VAProfileNone);
    CHECK(vt.vaQueryConfigEntrypoints(&ctx, VAProfileNone, ep, &n) == VA_STATUS_SUCCESS && n == 1 &&
          ep[0] == VAEntrypointVideoProc);
    CHECK(vt.vaCreateConfig(&ctx, VAProfileNone, VAEntrypointVLD, NULL, 0, &cfg) ==
          VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT);
    CHECK(vt.vaCreateConfig(&ctx, VAProfileMPEG2Main, VAEntrypointVideoProc, NULL, 0, &cfg) ==
          VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT);
    VAConfigAttrib rt = {.type = VAConfigAttribRTFormat};
    CHECK(vt.vaGetConfigAttributes(&ctx, VAProfileNone, VAEntrypointVideoProc, &rt, 1) ==
              VA_STATUS_SUCCESS &&
          rt.value == VA_RT_FORMAT_YUV420);
    CHECK(vt.vaCreateConfig(&ctx, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &cfg) ==
          VA_STATUS_SUCCESS);
    /* ffmpeg's VPP context: the picture size or 0x0, no render targets; no MSVDX state. */
    CHECK(vt.vaCreateContext(&ctx, cfg, 0, 0, VA_PROGRESSIVE, NULL, 0, &vc) == VA_STATUS_SUCCESS);
    const uint32_t bos_ctx = hw.live_bos;

    /* Caps: Deinterlacing / Bob, no references, colour standards passed through. */
    un = 4;
    CHECK(vpp.vaQueryVideoProcFilters(&ctx, vc, filters, &un) == VA_STATUS_SUCCESS && un == 1 &&
          filters[0] == VAProcFilterDeinterlacing);
    un = 0;
    CHECK(vpp.vaQueryVideoProcFilters(&ctx, vc, filters, &un) == VA_STATUS_ERROR_MAX_NUM_EXCEEDED &&
          un == 1);
    un = 4;
    CHECK(vpp.vaQueryVideoProcFilterCaps(&ctx, vc, VAProcFilterDeinterlacing, dcaps, &un) ==
              VA_STATUS_SUCCESS &&
          un == 1 && dcaps[0].type == VAProcDeinterlacingBob);
    CHECK(vpp.vaQueryVideoProcFilterCaps(&ctx, vc, VAProcFilterNoiseReduction, dcaps, &un) ==
          VA_STATUS_ERROR_UNSUPPORTED_FILTER);
    CHECK(vpp.vaQueryVideoProcFilters(&ctx, vc + 1u, filters, &un) ==
          VA_STATUS_ERROR_INVALID_CONTEXT);
    /* An uninitialized struct (garbage pointers): the lists are the driver's own. */
    memset(&pcaps, 0xff, sizeof(pcaps));
    CHECK(vpp.vaQueryVideoProcPipelineCaps(&ctx, vc, NULL, 0, &pcaps) == VA_STATUS_SUCCESS &&
          pcaps.num_forward_references == 0u && pcaps.num_backward_references == 0u &&
          pcaps.num_input_color_standards == 4u && pcaps.mirror_flags == 0u &&
          pcaps.input_color_standards[3] == VAProcColorStandardExplicit &&
          pcaps.num_output_pixel_formats == 1u && pcaps.output_pixel_format[0] == VA_FOURCC_NV12 &&
          pcaps.max_input_width == 1920u && pcaps.max_input_height == 1088u &&
          pcaps.max_output_width == 1920u && pcaps.min_output_height == 3u);
    /* A Bob pipeline reports Bob's 720x576 input limit. */
    {
        VABufferID one = 1u;
        CHECK(vpp.vaQueryVideoProcPipelineCaps(&ctx, vc, &one, 1, &pcaps) == VA_STATUS_SUCCESS &&
              pcaps.max_input_width == 720u && pcaps.max_input_height == 576u &&
              pcaps.max_output_height == 576u);
    }
    /* The VideoProc config's surfaces are the decoder's (gst elements build their caps from
     * these: vaapidecodebin's vaapipostproc must take 720p and 1080p decodes). */
    {
        VASurfaceAttrib sa[6];
        unsigned int ns = 6u;
        CHECK(vt.vaQuerySurfaceAttributes(&ctx, cfg, sa, &ns) == VA_STATUS_SUCCESS && ns == 6u &&
              sa[3].type == VASurfaceAttribMaxWidth && sa[3].value.value.i == 1920 &&
              sa[5].type == VASurfaceAttribMaxHeight && sa[5].value.value.i == 1088 &&
              sa[2].value.value.i == 16);
    }

    CHECK(vt.vaCreateSurfaces(&ctx, 720, 576, VA_RT_FORMAT_YUV420, 3, s) == VA_STATUS_SUCCESS);
    struct pb_va_surface *in = pb_va_lookup_surface(mv.drv, s[0]);
    struct pb_va_surface *out = pb_va_lookup_surface(mv.drv, s[1]);
    VAProcFilterParameterBufferDeinterlacing df = {.type = VAProcFilterDeinterlacing,
                                                   .algorithm = VAProcDeinterlacingBob};
    CHECK(vt.vaCreateBuffer(&ctx, vc, VAProcFilterParameterBufferType, sizeof(df), 1, &df, &fbuf) ==
          VA_STATUS_SUCCESS);
    VARectangle region = {0, 0, 720, 576};
    VAProcPipelineParameterBuffer pipe = {.surface = s[0],
                                          .surface_region = &region,
                                          .surface_color_standard = VAProcColorStandardExplicit,
                                          .output_color_standard = VAProcColorStandardExplicit,
                                          .output_background_color = 0xff000000u,
                                          .filters = &fbuf,
                                          .num_filters = 1};

    /* ffmpeg's top field: one draw of the region, fenced into the output's syncobj. */
    CHECK(vpp_call(&ctx, vc, s[1], &pipe, NULL) == VA_STATUS_SUCCESS);
    CHECK(mv.calls == 1u && mv.lock_free && mv.last.job.field == 0u && !mv.last.job.copy &&
          mv.last.job.width == 720u && mv.last.job.height == 576u &&
          mv.last.job.src.stride == 1024u && mv.last.job.src.chroma_offset == in->chroma_offset &&
          mv.last.src_handle == in->bo.handle && mv.last.dst_handle == out->bo.handle &&
          mv.last.dst_size == out->bo.size);
    CHECK(mv.fences == 1u && mv.fence_handle == out->bo.handle &&
          mv.fence_syncobj == out->syncobj && out->submitted && !out->last_failed &&
          mv.drv->counters.vpp_jobs == 1u);
    /* The VideoProc output is exportable immediately (no CPU wait) and exports
     * the same BO handle that carries the bob passes' reservation write fences. */
    const uint32_t waits = hw.wait_calls;
    {
        VADRMPRIMESurfaceDescriptor desc;
        CHECK(vt.vaExportSurfaceHandle(&ctx, s[1], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                       VA_EXPORT_SURFACE_READ_ONLY |
                                           VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                       &desc) == VA_STATUS_SUCCESS);
        CHECK(hw.wait_calls == waits && hw.last_export_handle == out->bo.handle &&
              hw.last_export_handle == mv.last.dst_handle &&
              hw.last_export_handle == mv.fence_handle);
        CHECK(desc.fourcc == VA_FOURCC_NV12 && desc.width == 720u && desc.height == 576u &&
              desc.num_objects == 1u && desc.objects[0].fd == 42 &&
              desc.objects[0].size == out->bo.size &&
              desc.objects[0].drm_format_modifier == DRM_FORMAT_MOD_LINEAR);
        CHECK(desc.num_layers == 2u && desc.layers[0].drm_format == DRM_FORMAT_R8 &&
              desc.layers[0].num_planes == 1u && desc.layers[0].offset[0] == 0u &&
              desc.layers[0].pitch[0] == out->stride &&
              desc.layers[1].drm_format == DRM_FORMAT_GR88 && desc.layers[1].num_planes == 1u &&
              desc.layers[1].offset[0] == out->chroma_offset &&
              desc.layers[1].pitch[0] == out->stride);
        CHECK(vt.vaExportSurfaceHandle(&ctx, s[1], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                       VA_EXPORT_SURFACE_READ_ONLY |
                                           VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &desc) == VA_STATUS_SUCCESS);
        CHECK(hw.wait_calls == waits && desc.num_layers == 1u &&
              desc.layers[0].drm_format == DRM_FORMAT_NV12 && desc.layers[0].num_planes == 2u &&
              desc.layers[0].offset[0] == 0u && desc.layers[0].pitch[0] == out->stride &&
              desc.layers[0].offset[1] == out->chroma_offset &&
              desc.layers[0].pitch[1] == out->stride);
    }
    CHECK(vt.vaSyncSurface(&ctx, s[1]) == VA_STATUS_SUCCESS && hw.wait_calls == waits + 1u);

    /* The bottom field; BOTTOM_FIELD_FIRST only orders the calls. */
    vt.vaDestroyBuffer(&ctx, fbuf);
    df.flags = VA_DEINTERLACING_BOTTOM_FIELD | VA_DEINTERLACING_BOTTOM_FIELD_FIRST;
    CHECK(vt.vaCreateBuffer(&ctx, vc, VAProcFilterParameterBufferType, sizeof(df), 1, &df, &fbuf) ==
          VA_STATUS_SUCCESS);
    CHECK(vpp_call(&ctx, vc, s[1], &pipe, NULL) == VA_STATUS_SUCCESS && mv.last.job.field == 1u);

    /* Refusals cost no draw and count. */
    const uint32_t calls = mv.calls, refused = mv.drv->counters.refused_op;
    static const uint32_t bad_flags[2] = {VA_DEINTERLACING_ONE_FIELD, VA_DEINTERLACING_FMD_ENABLE};
    for (unsigned k = 0; k < 2; k++) {
        vt.vaDestroyBuffer(&ctx, fbuf);
        df.flags = bad_flags[k];
        CHECK(vt.vaCreateBuffer(&ctx, vc, VAProcFilterParameterBufferType, sizeof(df), 1, &df,
                                &fbuf) == VA_STATUS_SUCCESS);
        CHECK(vpp_call(&ctx, vc, s[1], &pipe, NULL) == VA_STATUS_ERROR_UNSUPPORTED_FILTER);
    }
    vt.vaDestroyBuffer(&ctx, fbuf);
    df.flags = 0;
    df.algorithm = VAProcDeinterlacingMotionAdaptive;
    CHECK(vt.vaCreateBuffer(&ctx, vc, VAProcFilterParameterBufferType, sizeof(df), 1, &df, &fbuf) ==
          VA_STATUS_SUCCESS);
    CHECK(vpp_call(&ctx, vc, s[1], &pipe, NULL) == VA_STATUS_ERROR_UNSUPPORTED_FILTER);
    vt.vaDestroyBuffer(&ctx, fbuf);
    df.algorithm = VAProcDeinterlacingBob;
    CHECK(vt.vaCreateBuffer(&ctx, vc, VAProcFilterParameterBufferType, sizeof(df), 1, &df, &fbuf) ==
          VA_STATUS_SUCCESS);
    VAProcPipelineParameterBuffer bad = pipe;
    bad.surface = s[1]; /* input == output */
    CHECK(vpp_call(&ctx, vc, s[1], &bad, NULL) == VA_STATUS_ERROR_INVALID_SURFACE);
    VARectangle odd = {2, 0, 716, 576}, field_row = {0, 2, 720, 572}, small = {0, 0, 720, 2};
    const VARectangle *regions[3] = {&odd, &field_row, &small};
    for (unsigned k = 0; k < 3; k++) {
        bad = pipe;
        bad.surface_region = regions[k];
        bad.output_region = regions[k]->x || regions[k]->y ? NULL : regions[k];
        CHECK(vpp_call(&ctx, vc, s[1], &bad, NULL) == VA_STATUS_ERROR_INVALID_PARAMETER);
    }
    VARectangle scaled = {0, 0, 360, 288};
    bad = pipe, bad.output_region = &scaled; /* scaling */
    CHECK(vpp_call(&ctx, vc, s[1], &bad, NULL) == VA_STATUS_ERROR_INVALID_PARAMETER);
    bad = pipe, bad.output_color_standard = VAProcColorStandardBT709;
    CHECK(vpp_call(&ctx, vc, s[1], &bad, NULL) == VA_STATUS_ERROR_INVALID_PARAMETER);
    bad = pipe, bad.rotation_state = VA_ROTATION_90;
    CHECK(vpp_call(&ctx, vc, s[1], &bad, NULL) == VA_STATUS_ERROR_INVALID_PARAMETER);
    bad = pipe, bad.num_filters = 0, bad.filter_flags = VA_TOP_FIELD;
    CHECK(vpp_call(&ctx, vc, s[1], &bad, NULL) == VA_STATUS_ERROR_INVALID_PARAMETER);
    /* A decode buffer on a VPP context (its vaEndPicture then has no pipeline: two refusals). */
    CHECK(vt.vaCreateBuffer(&ctx, vc, VAPictureParameterBufferType, 32, 1, NULL, &mbuf) ==
          VA_STATUS_SUCCESS);
    CHECK(vpp_call(&ctx, vc, s[1], &pipe, &mbuf) == VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE);
    vt.vaDestroyBuffer(&ctx, mbuf);
    /* A failed decode in: no draw. */
    in->last_failed = true;
    CHECK(vpp_call(&ctx, vc, s[1], &pipe, NULL) == VA_STATUS_ERROR_DECODING_ERROR);
    in->last_failed = false;
    CHECK(mv.calls == calls && mv.drv->counters.refused_op == refused + 14u);

    /* No filter: a copy of the region. */
    bad = pipe, bad.num_filters = 0, bad.filters = NULL;
    CHECK(vpp_call(&ctx, vc, s[1], &bad, NULL) == VA_STATUS_SUCCESS && mv.last.job.copy);

    /* A failed draw (nothing left in flight), fence import or pass completion: the output is
     * untrusted and sync says so. */
    uint32_t fenced = mv.fences, checked = mv.checks;
    mv.rc = -EIO;
    CHECK(vpp_call(&ctx, vc, s[1], &pipe, NULL) == VA_STATUS_ERROR_OPERATION_FAILED &&
          out->last_failed && !out->submitted && mv.fences == fenced && mv.checks == checked + 1u);
    CHECK(vt.vaSyncSurface(&ctx, s[1]) == VA_STATUS_ERROR_DECODING_ERROR);
    CHECK(mv.check_waits == 0u);
    /* A failed fence import after queued passes: they are waited for before the output is
     * marked not submitted (a CPU writer then skips the wait); nothing else waits. */
    mv.rc = 0, mv.fence_rc = -ENOMEM;
    CHECK(vpp_call(&ctx, vc, s[1], &pipe, NULL) == VA_STATUS_ERROR_OPERATION_FAILED &&
          out->last_failed && !out->submitted && mv.check_waits == 1u && !out->shared_bo->retained);
    /* That wait failing (the passes may still run, the engine held): no writer touches the
     * output, as after a HOLD (cleared here by hand to go on). */
    mv.check_rc = 1;
    CHECK(vpp_call(&ctx, vc, s[1], &pipe, NULL) == VA_STATUS_ERROR_OPERATION_FAILED &&
          out->shared_bo->retained && mv.check_waits == 2u);
    out->shared_bo->retained = false;
    mv.fence_rc = 0, mv.check_rc = -EIO;
    CHECK(vpp_call(&ctx, vc, s[1], &pipe, NULL) == VA_STATUS_ERROR_OPERATION_FAILED &&
          out->last_failed && !out->submitted);
    CHECK(vt.vaSyncSurface(&ctx, s[1]) == VA_STATUS_ERROR_DECODING_ERROR);
    mv.check_rc = 0;
    CHECK(vpp_call(&ctx, vc, s[1], &pipe, NULL) == VA_STATUS_SUCCESS && !out->last_failed);

    /* The output destroyed while the draw runs (lock dropped): its BO lives until the draw
     * returns, no fence is imported, and the call reports the surface gone. */
    const uint32_t fences = mv.fences, bos = hw.live_bos;
    mv.destroy_during = s[2];
    CHECK(vpp_call(&ctx, vc, s[2], &pipe, NULL) == VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(mv.live_bos_during == bos && hw.live_bos == bos - 1u && mv.fences == fences);
    mv.destroy_during = VA_INVALID_SURFACE;

    /* Bob input above 720x576 is refused (ffmpeg's 1080 crop of a 1088-row surface), no draw. */
    CHECK(vt.vaCreateSurfaces(&ctx, 1920, 1080, VA_RT_FORMAT_YUV420, 2, hd) == VA_STATUS_SUCCESS);
    VARectangle full = {0, 0, 1920, 1080};
    bad = pipe, bad.surface = hd[0], bad.surface_region = &full;
    const uint32_t calls_hd = mv.calls;
    CHECK(vpp_call(&ctx, vc, hd[1], &bad, NULL) == VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED &&
          mv.calls == calls_hd);
    /* A copy (no filter) takes the decoder's sizes: the 1080 crop is one draw. */
    bad.num_filters = 0, bad.filters = NULL;
    CHECK(vpp_call(&ctx, vc, hd[1], &bad, NULL) == VA_STATUS_SUCCESS && mv.calls == calls_hd + 1u &&
          mv.last.job.copy && mv.last.job.width == 1920u && mv.last.job.height == 1080u);
    bad = pipe, bad.surface = hd[0];
    VARectangle wide = {0, 0, 724, 576}, tall = {0, 0, 720, 580};
    bad.surface_region = &wide;
    CHECK(vpp_call(&ctx, vc, hd[1], &bad, NULL) == VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);
    bad.surface_region = &tall;
    CHECK(vpp_call(&ctx, vc, hd[1], &bad, NULL) == VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED);

    /* The draw state belongs to the context: released with it, once. */
    CHECK(mv.released == 0u && hw.live_bos > bos_ctx);
    CHECK(vt.vaDestroyContext(&ctx, vc) == VA_STATUS_SUCCESS && mv.released == 1u);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS && mv.released == 1u && hw.live_bos == 0u);
}

/* vaPutSurface's overlay path (va_x11.c) over the mock Xv adaptor, display pins and clock. */
static int ov_submit(void *user, int drm_fd, const struct pb_va_submit *req)
{
    mxv.submit_seq = ++mxv.seq;
    return mock_submit(user, drm_fd, req);
}

/* A driver with three 64x64 MPEG-2 surfaces, the 3D path and the overlay path on the mock X
 * display, beside any other driver on it (the mocks keep their state). */
static struct pb_va_driver *overlay_driver(struct mock_hw *hw, struct pb_va_ops *ops,
                                           struct VADriverContext *ctx, struct VADriverVTable *vt,
                                           VASurfaceID *surfs, VAContextID *vactx)
{
    struct pb_va_driver *drv = mpeg2_open(hw, ops, ctx, vt, 0x8108u, POULSBO_STRIDES, surfs, vactx);
    drv->ops.bo_alloc_target = md_alloc_target;
    drv->ops.draw_nv12 = md_draw;
    drv->ops.draw_release = md_release;
    drv->ops.submit = ov_submit;
    drv->ops.bo_display_wait = mo_display_wait;
    drv->ops.clock_ns = mo_clock;
    hw->export_fd = 42;
    pb_va_x11_attach(drv, &mock_x11_ops, &mx);
    return drv;
}

/* The same, alone on fresh mocks. */
static struct pb_va_driver *overlay_open(struct mock_hw *hw, struct pb_va_ops *ops,
                                         struct VADriverContext *ctx, struct VADriverVTable *vt,
                                         VASurfaceID *surfs, VAContextID *vactx)
{
    struct pb_va_driver *drv = overlay_driver(hw, ops, ctx, vt, surfs, vactx);
    memset(&mx, 0, sizeof(mx));
    memset(&md, 0, sizeof(md));
    memset(&mxv, 0, sizeof(mxv));
    mx.width = 640, mx.height = 480, mx.depth = 24, mx.screen_width = 1024, mx.screen_height = 600;
    mx.auto_release = true; /* the 3D ring's buffers come back at each vblank */
    mxv.now = UINT64_C(1000000000);
    mxv.lock = &drv->lock;
    return drv;
}

/* One MPEG-2 picture into TARGET: vaEndPicture's status. */
static VAStatus ov_decode_status(struct VADriverContext *ctx, VAContextID vactx, VASurfaceID target)
{
    VAPictureParameterBufferMPEG2 pic;
    VAIQMatrixBufferMPEG2 iq;
    VASliceParameterBufferMPEG2 sps[4];
    uint8_t bs[128];
    VABufferID ids[4];
    mpeg2_inputs(&pic, &iq, sps, bs);
    CHECK(ctx->vtable->vaBeginPicture(ctx, vactx, target) == VA_STATUS_SUCCESS);
    mpeg2_buffers(ctx, vactx, &pic, &iq, sps, bs, ids);
    for (uint32_t i = 0; i < 4u; i++)
        render_one(ctx, vactx, ids[i]);
    const VAStatus st = ctx->vtable->vaEndPicture(ctx, vactx);
    for (uint32_t i = 0; i < 4u; i++)
        CHECK(ctx->vtable->vaDestroyBuffer(ctx, ids[i]) == VA_STATUS_SUCCESS);
    return st;
}

static void ov_decode(struct VADriverContext *ctx, VAContextID vactx, VASurfaceID target)
{
    CHECK(ov_decode_status(ctx, vactx, target) == VA_STATUS_SUCCESS);
}

static VAStatus ov_put(struct VADriverContext *ctx, VASurfaceID surf, uint32_t win,
                       unsigned int flags)
{
    return ctx->vtable->vaPutSurface(ctx, surf, (void *)(uintptr_t)win, 0, 0, 64, 64, 0, 0, 640,
                                     480, NULL, 0, flags);
}

static void ov_answer(int err)
{
    mxv.answers[mxv.answer_count++] = err;
}

/* Test buffers are little-endian, as the host and the i686 targets are. */
static void le16(uint8_t *at, uint32_t v)
{
    at[0] = (uint8_t)v;
    at[1] = (uint8_t)(v >> 8);
}

static void le32(uint8_t *at, uint32_t v)
{
    le16(at, v);
    le16(at + 2, v >> 16);
}

/* One xvAdaptorInfo at AT: its size (name padded to 4, then the formats). */
static size_t xv_adaptor(uint8_t *at, uint32_t base_id, const char *name, uint32_t ports,
                         uint32_t formats, uint8_t type)
{
    const size_t len = strlen(name);
    le32(at, base_id);
    le16(at + 4, (uint32_t)len);
    le16(at + 6, ports);
    le16(at + 8, formats);
    at[10] = type;
    memcpy(at + 12, name, len);
    return 12u + ((len + 3u) & ~(size_t)3u) + 8u * formats;
}

static void test_xv_wire(void)
{
    uint8_t out[PB_XV_PUT_IMAGE_BYTES];
    /* GrabPort (port, time), UngrabPort, StopVideo (port, drawable): 12 bytes; QueryAdaptors
     * (window) and ListImageFormats (port): 8. The major opcode byte is xcb's. */
    static const uint8_t grab[] = {0, 3, 3, 0, 0x77, 0, 0, 0, 0, 0, 0, 0};
    static const uint8_t ungrab[] = {0, 4, 3, 0, 0x77, 0, 0, 0, 0x78, 0x56, 0x34, 0x12};
    static const uint8_t stop[] = {0, 9, 3, 0, 0x77, 0, 0, 0, 0x34, 0x12, 0x40, 0};
    static const uint8_t adaptors[] = {0, 1, 2, 0, 0xd0, 0x01, 0, 0};
    static const uint8_t formats[] = {0, 16, 2, 0, 0x77, 0, 0, 0};
    memset(out, 0xee, sizeof(out));
    CHECK(pb_xv_request(out, PB_XV_GRAB_PORT, 0x77, 0) == 12u && !memcmp(out, grab, 12));
    CHECK(pb_xv_request(out, PB_XV_UNGRAB_PORT, 0x77, 0x12345678) == 12u &&
          !memcmp(out, ungrab, 12));
    CHECK(pb_xv_request(out, PB_XV_STOP_VIDEO, 0x77, 0x401234) == 12u && !memcmp(out, stop, 12));
    memset(out, 0xee, sizeof(out));
    CHECK(pb_xv_request(out, PB_XV_QUERY_ADAPTORS, 0x1d0, 9) == 8u && !memcmp(out, adaptors, 8) &&
          out[8] == 0xee);
    CHECK(pb_xv_request(out, PB_XV_LIST_IMAGE_FORMATS, 0x77, 9) == 8u && !memcmp(out, formats, 8));

    /* PutImage: the 40-byte request, then the payload; INT16 fields keep their sign. */
    const struct poulsback_pbs1 image = {POULSBACK_PBS1_FOURCC, 0x00c0ffee, 2048, 0x110000,
                                         POULSBACK_PBS1_BT709,  {0, 0, 0}};
    const struct pb_va_rect src = {2, 4, 1916, 1080};
    const struct pb_va_rect dst = {-8, 30, 1280, 720};
    static const uint8_t put[40] = {0,    18, 18,   0,    0x77, 0,    0,    0,    0x34, 0x12,
                                    0x40, 0,  0x88, 0,    0,    0,    'P',  'B',  'S',  '1',
                                    2,    0,  4,    0,    0x7c, 0x07, 0x38, 0x04, 0xf8, 0xff,
                                    30,   0,  0x00, 0x05, 0xd0, 0x02, 0x80, 0x07, 0x40, 0x04};
    memset(out, 0xee, sizeof(out));
    pb_xv_put_image(out, 0x77, 0x401234, 0x88, &image, 1920, 1088, &src, &dst);
    CHECK(!memcmp(out, put, sizeof(put)) && !memcmp(out + 40, &image, POULSBACK_PBS1_SIZE));

    /* QueryAdaptors' reply: the input image adaptors with ports, in order, at most MAX. */
    uint8_t reply[512] = {0};
    uint32_t ports[PB_XV_MAX_PORTS] = {0};
    size_t at = 32;
    at += xv_adaptor(reply + at, 0x50, "Poulsback Textured Video", 16, 2, 0x11);
    const size_t second = at;
    at += xv_adaptor(reply + at, 0x77, "Poulsback Overlay", 1, 1, 0x13);
    at += xv_adaptor(reply + at, 0x90, "vid", 1, 0, 0x05);        /* no image mask */
    at += xv_adaptor(reply + at, 0xa0, "noports", 0, 1, 0x11);    /* no port */
    at += xv_adaptor(reply + at, 0xb0, "out", 2, 1, 0x12);        /* output */
    at += xv_adaptor(reply + at, 0xc0, "Last Image", 1, 0, 0x11); /* after odd-length names */
    reply[0] = 1;
    le32(reply + 4, (uint32_t)(at - 32) / 4u);
    le16(reply + 8, 6);
    CHECK(pb_xv_image_ports(reply, ports, PB_XV_MAX_PORTS) == 3u && ports[0] == 0x50 &&
          ports[1] == 0x77 && ports[2] == 0xc0);
    CHECK(pb_xv_image_ports(reply, ports, 1) == 1u && ports[0] == 0x50);
    le16(reply + 8, 2); /* the adaptor count bounds the walk */
    CHECK(pb_xv_image_ports(reply, ports, PB_XV_MAX_PORTS) == 2u);
    le16(reply + 8, 6);
    le32(reply + 4, (uint32_t)(second + 39 - 32) / 4u); /* the second adaptor cut short */
    CHECK(pb_xv_image_ports(reply, ports, PB_XV_MAX_PORTS) == 1u && ports[0] == 0x50);
    le32(reply + 4, 0);
    CHECK(pb_xv_image_ports(reply, ports, PB_XV_MAX_PORTS) == 0u);

    /* ListImageFormats' reply: 128-byte entries, the id first. */
    memset(reply, 0, sizeof(reply));
    le32(reply + 4, 3u * 128u / 4u);
    le32(reply + 8, 3);
    le32(reply + 32, 0x32315659);       /* YV12 */
    le32(reply + 32 + 128, 0x30323449); /* I420 */
    le32(reply + 32 + 256, POULSBACK_PBS1_FOURCC);
    reply[32 + 128 + 4] = 0x50; /* a red mask byte, not an id */
    CHECK(pb_xv_lists_image(reply, POULSBACK_PBS1_FOURCC) && pb_xv_lists_image(reply, 0x32315659));
    CHECK(!pb_xv_lists_image(reply, 0x59565955));
    le32(reply + 8, 2);
    CHECK(!pb_xv_lists_image(reply, POULSBACK_PBS1_FOURCC)); /* past the count */
    le32(reply + 8, 3);
    le32(reply + 4, 2u * 128u / 4u);
    CHECK(!pb_xv_lists_image(reply, POULSBACK_PBS1_FOURCC)); /* past the reply */
}

static void test_x11_overlay_route(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID sf[3];
    VAContextID vactx;
    const uint32_t win = 0x400001u, win2 = 0x400002u, win3 = 0x400003u;
    struct pb_va_driver *drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    const struct pb_va_overlay_counters *n = &drv->overlay.counters;
    struct pb_va_surface *s0 = pb_va_lookup_surface(drv, sf[0]);

    /* A decoded frame: its decode finishes first (the plane reads without fences), the port is
     * found and grabbed, the surface's whole BO is imported as a depth-24 container, and the
     * frame goes out as PBS1 with no 3D draw and no Present. */
    ov_decode(&ctx, vactx, sf[0]);
    CHECK(s0->submitted);
    const uint32_t syncs = hw.wait_calls;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(hw.wait_calls == syncs + 1u && !s0->submitted);
    CHECK(mxv.opens == 1u && mxv.grabbed && mxv.puts == 1u && mxv.plane_on);
    CHECK(md.calls == 0u && mx.present_count == 0u && drv->present.frames == 0u);
    CHECK(n->shown == 1u && n->imports == 1u && hw.last_export_handle == s0->bo.handle);
    CHECK(mx.last_pitch == s0->stride && mx.last_w == s0->stride / 4u &&
          mx.last_h * s0->stride == s0->bo.size && mx.last_depth == POULSBACK_PBS1_DEPTH);
    CHECK(mxv.last.magic == POULSBACK_PBS1_FOURCC && mxv.last.pixmap == s0->overlay_pixmap &&
          mxv.last.pitch == s0->stride && mxv.last.chroma_offset == s0->chroma_offset &&
          mxv.last.flags == 0u && !mxv.last.reserved[0] && !mxv.last.reserved[1] &&
          !mxv.last.reserved[2]);
    CHECK(mxv.last_width == 64u && mxv.last_height == 64u && mxv.last_window == win &&
          mxv.last_src.width == 64u && mxv.last_dst.width == 640u && mxv.last_dst.height == 480u);
    CHECK(s0->overlay_shown && drv->overlay.current == sf[0]);

    /* Imported once per surface; BT.709 recorded in the payload. */
    CHECK(ov_put(&ctx, sf[0], win, VA_SRC_BT709) == VA_STATUS_SUCCESS);
    CHECK(n->imports == 1u && mxv.puts == 2u && mxv.last.flags == POULSBACK_PBS1_BT709 &&
          mx.live_pixmaps == 1u && hw.wait_calls == syncs + 1u);
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    CHECK(n->imports == 2u && mx.live_pixmaps == 2u && drv->overlay.current == sf[1] &&
          mxv.opens == 1u);

    /* BadAlloc: this frame on the 3D path (drawn and presented, not dropped), then 15 more
     * without asking, then the overlay again. */
    ov_answer(POULSBACK_PBS1_NOT_NOW);
    uint32_t puts = mxv.puts;
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    CHECK(md.calls == 1u && mx.present_count == 1u && drv->present.frames == 1u &&
          n->sgx[PB_VA_OVERLAY_NOT_NOW] == 1u && !mxv.plane_on && drv->overlay.current == 0u);
    CHECK(ring_of(drv, win)->overlay_backoff == PB_VA_OVERLAY_BACKOFF_FRAMES);
    for (uint32_t i = 0; i < PB_VA_OVERLAY_BACKOFF_FRAMES; i++)
        CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.puts == puts + 1u && n->sgx[PB_VA_OVERLAY_BACKOFF] == PB_VA_OVERLAY_BACKOFF_FRAMES &&
          md.calls == 1u + PB_VA_OVERLAY_BACKOFF_FRAMES);
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.puts == puts + 2u && mxv.plane_on && n->shown == 4u);
    /* A ConfigureNotify ends the backoff at once (a move or resize may fit the plane now). */
    ov_answer(POULSBACK_PBS1_NOT_NOW);
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS && n->sgx[PB_VA_OVERLAY_NOT_NOW] == 2u);
    mx.configure_pending = true;
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS && mxv.plane_on && n->shown == 5u);

    /* BadValue: this frame on the 3D path, the next one on the overlay. */
    ov_answer(POULSBACK_PBS1_BAD_RECT);
    const uint32_t drawn = md.calls;
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    CHECK(md.calls == drawn + 1u && n->sgx[PB_VA_OVERLAY_BAD_RECT] == 1u && !mxv.plane_on);
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS && mxv.plane_on && n->shown == 6u);

    /* BadMatch: this window stays on the 3D path for good; another window still tries. */
    ov_answer(POULSBACK_PBS1_NEVER);
    puts = mxv.puts;
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.puts == puts + 1u && n->sgx[PB_VA_OVERLAY_NEVER] == 2u && md.calls == drawn + 3u &&
          ring_of(drv, win)->overlay_never);
    /* The plane is off for good: the port goes back to other Xv clients until a frame takes it
     * again. */
    CHECK(!mxv.grabbed && mxv.ungrabs == mxv.grabs);
    CHECK(ov_put(&ctx, sf[1], win2, 0) == VA_STATUS_SUCCESS && mxv.plane_on &&
          mxv.last_window == win2);
    /* Answers outside the contract (BadAccess is reserved; the grab keeps other clients off):
     * the 3D path for that window. */
    ov_answer(POULSBACK_PBS1_GRABBED);
    CHECK(ov_put(&ctx, sf[1], win2, 0) == VA_STATUS_SUCCESS);
    CHECK(ring_of(drv, win2)->overlay_never && n->sgx[PB_VA_OVERLAY_FAILED] == 1u &&
          md.calls == drawn + 4u && mxv.opens == 1u && !mxv.closes);
    ov_answer(17 /* BadImplementation */);
    CHECK(ov_put(&ctx, sf[1], win3, 0) == VA_STATUS_SUCCESS);
    CHECK(n->sgx[PB_VA_OVERLAY_FAILED] == 2u && ring_of(drv, win3)->overlay_never);

    /* A window on the plane that turns to the 3D path by itself (clip rectangles, fields):
     * the plane goes off first, so its next overlay frame paints the key again. */
    ring_of(drv, win3)->overlay_never = false;
    CHECK(ov_put(&ctx, sf[1], win3, 0) == VA_STATUS_SUCCESS && mxv.plane_on);
    VARectangle clip = {0, 0, 320, 240};
    const uint32_t stops = mxv.stops;
    CHECK(vt.vaPutSurface(&ctx, sf[1], (void *)(uintptr_t)win3, 0, 0, 64, 64, 0, 0, 640, 480, &clip,
                          1, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.stops == stops + 1u && !mxv.plane_on && n->sgx[PB_VA_OVERLAY_INELIGIBLE] == 1u &&
          md.last.clip_count == 1u);
    /* An odd crop is not the plane's (its source starts and sizes are even); an odd-sized
     * surface is, as an even image (its padding column) cropped evenly. */
    VASurfaceID odd;
    CHECK(vt.vaCreateSurfaces(&ctx, 63, 64, VA_RT_FORMAT_YUV420, 1, &odd) == VA_STATUS_SUCCESS);
    CHECK(vt.vaPutSurface(&ctx, odd, (void *)(uintptr_t)win3, 0, 0, 63, 64, 0, 0, 640, 480, NULL, 0,
                          0) == VA_STATUS_SUCCESS);
    CHECK(vt.vaPutSurface(&ctx, sf[1], (void *)(uintptr_t)win3, 1, 0, 62, 64, 0, 0, 640, 480, NULL,
                          0, 0) == VA_STATUS_SUCCESS);
    CHECK(n->sgx[PB_VA_OVERLAY_INELIGIBLE] == 3u && n->imports == 2u);
    CHECK(vt.vaPutSurface(&ctx, odd, (void *)(uintptr_t)win3, 0, 0, 62, 64, 0, 0, 640, 480, NULL, 0,
                          0) == VA_STATUS_SUCCESS);
    CHECK(mxv.plane_on && mxv.last_width == 64u && mxv.last_height == 64u &&
          mxv.last_src.width == 62u && n->imports == 3u);

    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(!mxv.grabbed && mx.live_pixmaps == 0u && mx.live_queues == 0u);
}

static void test_x11_overlay_release(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID sf[3];
    VAContextID vactx;
    const uint32_t win = 0x400001u;
    struct pb_va_driver *drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    const struct pb_va_overlay_counters *n = &drv->overlay.counters;
    struct pb_va_surface *s0 = pb_va_lookup_surface(drv, sf[0]);
    struct pb_va_surface *s1 = pb_va_lookup_surface(drv, sf[1]);
    struct pb_va_surface *s2 = pb_va_lookup_surface(drv, sf[2]);

    /* Exact release: a decode into a surface the plane read waits, with the driver's lock
     * dropped, until the kernel reports no display pin, and only then submits. */
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    mxv_pin(s0->bo.handle); /* the load that replaced it is not done yet */
    mxv.release_on_wait = true;
    ov_decode(&ctx, vactx, sf[0]);
    CHECK(mxv.checks == 1u && mxv.waits == 1u && mxv.wait_seq < mxv.submit_seq &&
          mxv.last_timeout == PB_VA_OVERLAY_RELEASE_WAIT_NS && !mxv.pinned_count);
    CHECK(!s0->overlay_shown && n->release_waits == 1u && n->release_wait_max_ns == 16000000u);
    /* A surface the plane never showed: no kernel call at all. */
    ov_decode(&ctx, vactx, sf[2]);
    CHECK(mxv.checks == 1u && mxv.waits == 1u);
    /* Shown and already released: one check, no wait. */
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    ov_decode(&ctx, vactx, sf[1]);
    CHECK(mxv.checks == 2u && mxv.waits == 1u && !s1->overlay_shown);
    /* The plane's own image (still current): a non-orphanable writer waits (bounded) and is
     * refused with VA_STATUS_ERROR_SURFACE_BUSY so nothing writes the BO:
     * vaPutImage, a derived image's writable map, a write export, and a decode while a derived
     * image aliases the BO (shared_bo->refs > 1). */
    mxv_pin(s0->bo.handle);
    mxv.release_on_wait = false;
    const uint32_t submits = hw.submit_count;
    {
        VAImageFormat fmt = {
            .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12};
        VAImage up, der;
        VADRMPRIMESurfaceDescriptor prime;
        uint8_t *bo = (uint8_t *)s0->bo.cpu, *m = NULL;
        CHECK(vt.vaCreateImage(&ctx, &fmt, 64, 64, &up) == VA_STATUS_SUCCESS);
        CHECK(vt.vaMapBuffer(&ctx, up.buf, (void **)&m) == VA_STATUS_SUCCESS && m);
        memset(m, 0xa5, up.data_size);
        CHECK(vt.vaUnmapBuffer(&ctx, up.buf) == VA_STATUS_SUCCESS);
        memset(bo, 0x11, s0->bo.size);
        CHECK(vt.vaPutImage(&ctx, sf[0], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) ==
              VA_STATUS_ERROR_SURFACE_BUSY);
        CHECK(mxv.waits == 2u && n->refused_while_shown == 1u && s0->overlay_shown &&
              n->release_wait_max_ns == PB_VA_OVERLAY_RELEASE_WAIT_NS);
        CHECK(vt.vaDeriveImage(&ctx, sf[0], &der) == VA_STATUS_SUCCESS);
        /* With a derived image aliasing the BO (refs > 1), decode cannot orphan and is refused. */
        CHECK(ov_decode_status(&ctx, vactx, sf[0]) == VA_STATUS_ERROR_SURFACE_BUSY);
        CHECK(mxv.waits == 3u && hw.submit_count == submits && n->refused_while_shown == 2u &&
              s0->overlay_shown);
        m = NULL;
        CHECK(vt.vaMapBuffer(&ctx, der.buf, (void **)&m) == VA_STATUS_ERROR_SURFACE_BUSY && !m);
        CHECK(vt.vaExportSurfaceHandle(&ctx, sf[0], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                       VA_EXPORT_SURFACE_WRITE_ONLY |
                                           VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                       &prime) == VA_STATUS_ERROR_SURFACE_BUSY);
        CHECK(mxv.waits == 5u && n->refused_while_shown == 4u && s0->overlay_shown);
        CHECK(bo[0] == 0x11u && bo[s0->chroma_offset] == 0x11u);
        /* A display wait without an answer (any error) says nothing about the pin: kept, the
         * writer refused, at the first check and after the bounded wait alike. */
        mxv.wait_error = -EIO;
        CHECK(vt.vaPutImage(&ctx, sf[0], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) ==
              VA_STATUS_ERROR_SURFACE_BUSY);
        CHECK(ov_decode_status(&ctx, vactx, sf[0]) == VA_STATUS_ERROR_SURFACE_BUSY);
        CHECK(mxv.waits == 5u && n->refused_while_shown == 6u && s0->overlay_shown &&
              hw.submit_count == submits && bo[0] == 0x11u);
        mxv.wait_error = 0;
        /* Retired (the replacing load is done): the same surface is writable again. */
        mxv_unpin(s0->bo.handle);
        CHECK(vt.vaPutImage(&ctx, sf[0], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) ==
              VA_STATUS_SUCCESS);
        CHECK(!s0->overlay_shown && bo[0] == 0xa5u && bo[s0->chroma_offset] == 0xa5u);
        CHECK(vt.vaMapBuffer(&ctx, der.buf, (void **)&m) == VA_STATUS_SUCCESS && m);
        CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroyImage(&ctx, der.image_id) == VA_STATUS_SUCCESS);
        CHECK(vt.vaDestroyImage(&ctx, up.image_id) == VA_STATUS_SUCCESS);
        ov_decode(&ctx, vactx, sf[0]);
        CHECK(hw.submit_count == submits + 1u && n->refused_while_shown == 6u && n->orphans == 0u);
    }
    /* Decode into an overlay-pinned current surface (refs == 1, release_on_wait = false):
     * orphans the pinned BO immediately without a 50 ms stall, submits to a fresh BO handle,
     * leaves the pinned BO untouched, and keeps the current pixmap deferred on the overlay until
     * the next vaPutSurface frees it on the X11 thread (zero X11 calls in vaEndPicture). */
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    {
        const uint32_t pinned_handle = s0->bo.handle;
        const uint32_t pinned_pixmap = s0->overlay_pixmap;
        const uint32_t live_before = mx.live_pixmaps;
        const uint32_t waits_before = mxv.waits;
        const uint32_t subs_before = hw.submit_count;
        mxv_pin(pinned_handle);
        mxv.release_on_wait = false;
        CHECK(ov_decode_status(&ctx, vactx, sf[0]) == VA_STATUS_SUCCESS);
        CHECK(hw.submit_count == subs_before + 1u && mxv.waits == waits_before &&
              n->refused_while_shown == 6u && n->orphans == 1u);
        CHECK(s0->bo.handle != pinned_handle && !s0->overlay_shown && !s0->overlay_pixmap);
        CHECK(has_bo_access(&hw, s0->bo.handle, true) && !has_bo_access(&hw, pinned_handle, true));
        CHECK(drv->overlay.current == 0u && drv->overlay.deferred_pixmap == pinned_pixmap &&
              mx.live_pixmaps == live_before);
        /* Next vaPutSurface replaces the plane and frees the deferred pixmap on the X11 thread. */
        CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
        CHECK(!drv->overlay.deferred_pixmap && mx.live_pixmaps == live_before - 1u);
        mxv_unpin(pinned_handle);
    }
    /* Decode into a non-current retiring surface whose wait times out (release_on_wait = false,
     * refs == 1): waits, then orphans the BO and queues its non-current pixmap for deferred X11
     * free on the next vaPutSurface (zero X11 calls during vaEndPicture). */
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    {
        const uint32_t pinned_handle = s0->bo.handle;
        const uint32_t pinned_pixmap = s0->overlay_pixmap;
        const uint32_t live_before = mx.live_pixmaps;
        const uint32_t waits_before = mxv.waits;
        const uint32_t subs_before = hw.submit_count;
        mxv_pin(pinned_handle);
        mxv.release_on_wait = false;
        CHECK(ov_decode_status(&ctx, vactx, sf[0]) == VA_STATUS_SUCCESS);
        CHECK(hw.submit_count == subs_before + 1u && mxv.waits == waits_before + 1u &&
              n->refused_while_shown == 6u && n->orphans == 2u);
        CHECK(s0->bo.handle != pinned_handle && !s0->overlay_shown && !s0->overlay_pixmap);
        CHECK(has_bo_access(&hw, s0->bo.handle, true) && !has_bo_access(&hw, pinned_handle, true));
        CHECK(drv->overlay.orphan_pixmap_count == 1u &&
              drv->overlay.orphan_pixmaps[0] == pinned_pixmap && mx.live_pixmaps == live_before);
        /* Next vaPutSurface drains the queued orphan pixmap on the X11 thread. */
        CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
        CHECK(drv->overlay.orphan_pixmap_count == 0u && mx.live_pixmaps == live_before - 1u);
        mxv_unpin(pinned_handle);
    }
    /* A derived image's buffer maps the BO: a derive alone (a read) does not wait, its map
     * for writes does (vaMapBuffer has no access mode; vaMapBuffer2's READ map does not). */
    CHECK(ov_put(&ctx, sf[2], win, 0) == VA_STATUS_SUCCESS);
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    mxv_pin(s2->bo.handle);
    mxv.release_on_wait = true;
    VAImage image;
    void *map = NULL;
    CHECK(vt.vaDeriveImage(&ctx, sf[2], &image) == VA_STATUS_SUCCESS);
    CHECK(mxv.waits == 6u && s2->overlay_shown);
#if VA_CHECK_VERSION(1, 21, 0)
    CHECK(vt.vaMapBuffer2(&ctx, image.buf, &map, VA_MAPBUFFER_FLAG_READ) == VA_STATUS_SUCCESS &&
          map && mxv.waits == 6u && s2->overlay_shown);
    CHECK(vt.vaUnmapBuffer(&ctx, image.buf) == VA_STATUS_SUCCESS);
#endif
    CHECK(vt.vaMapBuffer(&ctx, image.buf, &map) == VA_STATUS_SUCCESS && map);
    CHECK(mxv.waits == 7u && !s2->overlay_shown && !mxv.pinned_count);
    CHECK(vt.vaUnmapBuffer(&ctx, image.buf) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroyImage(&ctx, image.image_id) == VA_STATUS_SUCCESS);
    /* vaPutImage writes the surface the same way. */
    CHECK(ov_put(&ctx, sf[2], win, 0) == VA_STATUS_SUCCESS);
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    mxv_pin(s2->bo.handle);
    VAImageFormat nv12 = {
        .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12};
    CHECK(vt.vaCreateImage(&ctx, &nv12, 64, 64, &image) == VA_STATUS_SUCCESS);
    CHECK(vt.vaPutImage(&ctx, sf[2], image.image_id, 0, 0, 64, 64, 0, 0, 64, 64) ==
          VA_STATUS_SUCCESS);
    CHECK(mxv.waits == 8u && !s2->overlay_shown && !mxv.pinned_count);
    CHECK(vt.vaDestroyImage(&ctx, image.image_id) == VA_STATUS_SUCCESS);
    /* Two orphaned non-current pixmaps, each freed by vaTerminate with zero leaks. */
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(ov_put(&ctx, sf[2], win, 0) == VA_STATUS_SUCCESS);
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    mxv_pin(s0->bo.handle);
    mxv_pin(s2->bo.handle);
    mxv.release_on_wait = false;
    CHECK(ov_decode_status(&ctx, vactx, sf[0]) == VA_STATUS_SUCCESS);
    CHECK(ov_decode_status(&ctx, vactx, sf[2]) == VA_STATUS_SUCCESS);
    CHECK(drv->overlay.orphan_pixmap_count == 2u);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS && mx.live_pixmaps == 0u);

    /* A VPP job's output the plane read: the job is drawn only after the release. */
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    s2 = pb_va_lookup_surface(drv, sf[2]);
    drv->ops.draw_bob = mv_draw;
    drv->ops.draw_release = mv_release;
    drv->ops.bo_fence_to_syncobj = mv_fence;
    drv->ops.draw_bob_check = mv_check;
    memset(&mv, 0, sizeof(mv));
    mv.destroy_during = VA_INVALID_SURFACE;
    mv.ctx = &ctx;
    mv.drv = drv;
    VAConfigID vcfg;
    VAContextID vc;
    VABufferID fbuf;
    CHECK(vt.vaCreateConfig(&ctx, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &vcfg) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, vcfg, 0, 0, VA_PROGRESSIVE, NULL, 0, &vc) == VA_STATUS_SUCCESS);
    VAProcFilterParameterBufferDeinterlacing df = {.type = VAProcFilterDeinterlacing,
                                                   .algorithm = VAProcDeinterlacingBob};
    CHECK(vt.vaCreateBuffer(&ctx, vc, VAProcFilterParameterBufferType, sizeof(df), 1, &df, &fbuf) ==
          VA_STATUS_SUCCESS);
    VARectangle region = {0, 0, 64, 64};
    const VAProcPipelineParameterBuffer pipe = {
        .surface = sf[0], .surface_region = &region, .filters = &fbuf, .num_filters = 1};
    CHECK(ov_put(&ctx, sf[2], win, 0) == VA_STATUS_SUCCESS);
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    mxv_pin(s2->bo.handle);
    mxv.release_on_wait = true;
    CHECK(vpp_call(&ctx, vc, sf[2], &pipe, NULL) == VA_STATUS_SUCCESS);
    CHECK(mv.calls == 1u && mv.waits_at_draw == 1u && mxv.waits == 1u && !s2->overlay_shown &&
          !mxv.pinned_count);
    CHECK(vt.vaDestroyBuffer(&ctx, fbuf) == VA_STATUS_SUCCESS);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
}

static struct VADriverContext *g_ov_ctx;
static VASurfaceID g_ov_surface;
static pthread_t g_ov_thread;
static VAStatus g_ov_status;

static void *ov_thread_put(void *arg)
{
    VARectangle clip = {0, 0, 320, 240};
    const bool clipped = arg != NULL; /* the 3D path: clip rectangles */
    g_ov_status = g_ov_ctx->vtable->vaPutSurface(
        g_ov_ctx, g_ov_surface, (void *)(uintptr_t)0x400001u, 0, 0, 64, 64, 0, 0, 640, 480,
        clipped ? &clip : NULL, clipped ? 1u : 0u, 0);
    return NULL;
}

/* Another thread's put while a put's round trip runs: it goes as far as the wait for that
 * put's answer (one more of the driver's waiters) before this returns. */
static bool g_ov_clipped;

static void ov_concurrent_put(void)
{
    struct pb_va_driver *drv = (struct pb_va_driver *)g_ov_ctx->pDriverData;
    CHECK(pthread_create(&g_ov_thread, NULL, ov_thread_put, g_ov_clipped ? &g_ov_clipped : NULL) ==
          0);
    for (uint32_t waiters = 0; waiters < 2u;) {
        pthread_mutex_lock(&drv->lock);
        waiters = drv->active_waiters; /* the round trip's, then the new put's */
        pthread_mutex_unlock(&drv->lock);
        sched_yield();
    }
}

static void ov_concurrent_destroy(void)
{
    CHECK(g_ov_ctx->vtable->vaDestroySurfaces(g_ov_ctx, &g_ov_surface, 1) == VA_STATUS_SUCCESS);
}

static void test_x11_overlay_lifetime(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID sf[3];
    VAContextID vactx;
    const uint32_t win = 0x400001u;
    struct pb_va_driver *drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    const struct pb_va_overlay_counters *n = &drv->overlay.counters;

    /* vaDestroySurfaces frees a surface's pixmap; the plane's current one stays until the
     * plane shows another image, so the plane never loses its framebuffer mid-play. */
    for (uint32_t i = 0; i < 3u; i++)
        CHECK(ov_put(&ctx, sf[i], win, 0) == VA_STATUS_SUCCESS);
    CHECK(mx.live_pixmaps == 3u && n->imports == 3u);
    CHECK(vt.vaDestroySurfaces(&ctx, &sf[0], 1) == VA_STATUS_SUCCESS && mx.live_pixmaps == 2u);
    CHECK(vt.vaDestroySurfaces(&ctx, &sf[2], 1) == VA_STATUS_SUCCESS);
    CHECK(mx.live_pixmaps == 2u && drv->overlay.deferred_pixmap != 0u);
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    CHECK(mx.live_pixmaps == 1u && !drv->overlay.deferred_pixmap);
    /* vaTerminate: the plane stops, the port is ungrabbed, the GC and every pixmap freed. */
    const uint32_t stops = mxv.stops;
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(mxv.stops == stops + 1u && mxv.closes == 1u && !mxv.grabbed && mx.live_pixmaps == 0u);

    /* The current surface destroyed, then vaTerminate: the stop comes before its pixmap goes. */
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroySurfaces(&ctx, &sf[0], 1) == VA_STATUS_SUCCESS && mx.live_pixmaps == 1u);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(mxv.stops == 1u && !mxv.grabbed && mx.live_pixmaps == 0u);

    /* The window is destroyed: its ring closes, the port is given back. */
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    mx.gone = true;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(!mxv.grabbed && mxv.stops == 1u && mx.live_queues == 0u && mx.live_pixmaps == 1u);
    mx.gone = false;
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS && mx.live_pixmaps == 0u);

    /* While a put's round trip runs without the lock, another thread's put waits for its
     * answer and then goes to the plane too: it neither draws over the key under the plane nor
     * moves it. A vaDestroySurfaces of the surface on its way keeps the pixmap the plane now
     * shows until the plane shows another image. */
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    n = &drv->overlay.counters;
    g_ov_ctx = &ctx;
    g_ov_surface = sf[1];
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    mxv.during_put = ov_concurrent_put;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(pthread_join(g_ov_thread, NULL) == 0 && g_ov_status == VA_STATUS_SUCCESS);
    CHECK(md.calls == 0u && n->shown == 3u && mxv.puts == 3u &&
          mxv.last.pixmap == pb_va_lookup_surface(drv, sf[1])->overlay_pixmap &&
          drv->overlay.current == sf[1] && !drv->active_waiters);
    /* Its frame turns to the 3D path (clip rectangles): it waits all the same, then stops the
     * plane before it draws (the mock's Present checks the key is not under the plane). */
    g_ov_clipped = true;
    mxv.during_put = ov_concurrent_put;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(pthread_join(g_ov_thread, NULL) == 0 && g_ov_status == VA_STATUS_SUCCESS);
    CHECK(md.calls == 1u && mx.present_count == 1u && mxv.stops == 1u && !mxv.plane_on &&
          n->sgx[PB_VA_OVERLAY_INELIGIBLE] == 1u && !mxv.grabbed);
    g_ov_clipped = false;
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS && mxv.plane_on);
    g_ov_surface = sf[0];
    /* (the 3D buffers stay beside the surfaces' pixmaps: counts are relative) */
    const uint32_t live = mx.live_pixmaps; /* with sf[0]'s and sf[1]'s */
    mxv.during_put = ov_concurrent_destroy;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(mx.live_pixmaps == live && drv->overlay.deferred_pixmap != 0u && mxv.plane_on);
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS); /* frees sf[0]'s */
    CHECK(mx.live_pixmaps == live - 1u && !drv->overlay.deferred_pixmap);
    /* Destroyed during a put the adaptor refuses: the pixmap goes at once. */
    g_ov_surface = sf[2];
    CHECK(ov_put(&ctx, sf[2], win, 0) == VA_STATUS_SUCCESS && mx.live_pixmaps == live);
    ov_answer(POULSBACK_PBS1_NOT_NOW);
    mxv.during_put = ov_concurrent_destroy;
    CHECK(ov_put(&ctx, sf[2], win, 0) == VA_STATUS_ERROR_INVALID_SURFACE);
    CHECK(mx.live_pixmaps == live - 1u && !drv->overlay.deferred_pixmap && !mxv.plane_on &&
          !mxv.grabbed);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS && mx.live_pixmaps == 0u && !mxv.grabbed);

    /* No PBS1 adaptor on the display: every frame on the 3D path, the adaptor asked for again
     * only after PB_VA_OVERLAY_REPROBE_NS (or for another root). */
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    n = &drv->overlay.counters;
    mxv.open_rc = -1;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.opens == 1u && n->sgx[PB_VA_OVERLAY_NO_PORT] == 2u && md.calls == 2u &&
          n->imports == 0u && !mxv.grabs);
    mxv.now += PB_VA_OVERLAY_REPROBE_NS;
    mxv.open_rc = 0;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.opens == 2u && n->shown == 1u && md.calls == 2u);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);

    /* The port is another client's, or its GrabPort had no reply: the 3D path, the grab asked
     * for again after a second. */
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    n = &drv->overlay.counters;
    mxv.grab_rc = 1;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.grabs == 1u && n->sgx[PB_VA_OVERLAY_GRABBED] == 2u && md.calls == 2u);
    mxv.now += PB_VA_OVERLAY_REGRAB_NS;
    mxv.grab_rc = -1;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.grabs == 2u && n->sgx[PB_VA_OVERLAY_GRABBED] == 3u && md.calls == 3u);
    mxv.now += PB_VA_OVERLAY_REGRAB_NS;
    mxv.grab_rc = 0;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.grabs == 3u && mxv.opens == 1u && n->shown == 1u && md.calls == 3u);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS && !mxv.grabbed && mxv.closes == 1u);
}

/* The plane and the windows of one X connection: one window on the plane at a time, opacity,
 * fully clipped puts and answers outside the contract. */
static void test_x11_overlay_windows(void)
{
    struct mock_hw hw, hw2;
    struct pb_va_ops ops, ops2;
    struct VADriverContext ctx, ctx2;
    struct VADriverVTable vt, vt2;
    VASurfaceID sf[3], sf2[3];
    VAContextID vactx, vactx2;
    const uint32_t win = 0x400001u, win2 = 0x400002u;
    struct pb_va_driver *drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    const struct pb_va_overlay_counters *n = &drv->overlay.counters;

    /* One VA display, two live windows: the plane stays with the first; the second's frames
     * are drawn and presented, and the plane never moves away under the first one's key. */
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS && mxv.plane_window == win);
    CHECK(ov_put(&ctx, sf[1], win2, 0) == VA_STATUS_SUCCESS);
    CHECK(n->sgx[PB_VA_OVERLAY_OTHER_WINDOW] == 1u && md.calls == 1u && mx.present_count == 1u &&
          mxv.puts == 1u && mxv.plane_window == win && !mxv.stops);
    CHECK(ov_put(&ctx, sf[2], win, 0) == VA_STATUS_SUCCESS && mxv.puts == 2u && n->shown == 2u);
    /* The first window turns to the 3D path (clip rectangles): the plane stops, the port is
     * ungrabbed, and the second window's next frame takes the plane. */
    VARectangle clip = {0, 0, 320, 240};
    CHECK(vt.vaPutSurface(&ctx, sf[2], (void *)(uintptr_t)win, 0, 0, 64, 64, 0, 0, 640, 480, &clip,
                          1, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.stops == 1u && !mxv.plane_on && !mxv.grabbed && md.calls == 2u);
    CHECK(ov_put(&ctx, sf[1], win2, 0) == VA_STATUS_SUCCESS && mxv.plane_window == win2 &&
          mxv.grabs == 2u && n->shown == 3u);
    /* A put the application's rectangles clip away entirely: nothing drawn, and the plane's
     * older frame goes too. */
    clip = (VARectangle){700, 500, 10, 10};
    CHECK(vt.vaPutSurface(&ctx, sf[1], (void *)(uintptr_t)win2, 0, 0, 64, 64, 0, 0, 640, 480, &clip,
                          1, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.stops == 2u && !mxv.plane_on && !mxv.grabbed && md.calls == 2u &&
          !drv->overlay.current);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);

    /* A translucent window (the window manager's _NET_WM_WINDOW_OPACITY): the 3D path, the
     * property read once per window until a ConfigureNotify, the port never grabbed. */
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    n = &drv->overlay.counters;
    mxv.translucent = true;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(n->sgx[PB_VA_OVERLAY_TRANSLUCENT] == 2u && mxv.opacity_reads == 1u && md.calls == 2u &&
          !mxv.grabs && !mxv.puts);
    mxv.translucent = false;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS && !mxv.puts);
    mx.configure_pending = true;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.opacity_reads == 2u && mxv.puts == 1u && mxv.plane_on && n->shown == 1u);
    /* The window manager makes the shown window translucent (no ConfigureNotify comes): within
     * a second the plane stops and the frames go to the 3D path; opaque again, the plane comes
     * back at the next read. */
    mxv.translucent = true;
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS && mxv.puts == 2u &&
          mxv.opacity_reads == 2u);
    mxv.now += PB_VA_OVERLAY_OPACITY_CHECK_NS;
    CHECK(ov_put(&ctx, sf[2], win, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.opacity_reads == 3u && mxv.puts == 2u && !mxv.plane_on &&
          n->sgx[PB_VA_OVERLAY_TRANSLUCENT] == 4u);
    mxv.translucent = false;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS && mxv.puts == 2u);
    mxv.now += PB_VA_OVERLAY_OPACITY_CHECK_NS;
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.opacity_reads == 4u && mxv.puts == 3u && mxv.plane_on);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    /* A translucent window's put never waits for its decode, also once the verdict is due again:
     * the put's own path reads it again. */
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    mxv.translucent = true;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS && mxv.opacity_reads == 1u);
    mxv.now += PB_VA_OVERLAY_OPACITY_CHECK_NS;
    ov_decode(&ctx, vactx, sf[1]);
    const uint32_t syncs = hw.wait_calls;
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    CHECK(hw.wait_calls == syncs && mxv.opacity_reads == 2u && !mxv.puts && !mxv.grabs);
    mxv.translucent = false;
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);

    /* Two VA displays on one Display (two sinks of one process): one X client, one grab. The
     * second display's window stays on the 3D path while the first one's shows, and takes the
     * plane once that display is gone. */
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    struct pb_va_driver *drv2 = overlay_driver(&hw2, &ops2, &ctx2, &vt2, sf2, &vactx2);
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS && mxv.plane_window == win);
    mxv.lock = &drv2->lock;
    CHECK(ov_put(&ctx2, sf2[0], win2, 0) == VA_STATUS_SUCCESS);
    CHECK(drv2->overlay.counters.sgx[PB_VA_OVERLAY_OTHER_WINDOW] == 1u && mxv.grabs == 1u &&
          mxv.plane_window == win && md.calls == 1u);
    mxv.lock = &drv->lock;
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS && !mxv.grabbed && !mxv.plane_on);
    mxv.lock = &drv2->lock;
    CHECK(ov_put(&ctx2, sf2[0], win2, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.plane_window == win2 && mxv.grabs == 2u && drv2->overlay.counters.shown == 1u);
    CHECK(vt2.vaTerminate(&ctx2) == VA_STATUS_SUCCESS && !mxv.grabbed && mx.live_pixmaps == 0u);

    /* Answers outside the PBS1 contract (BadLength, BadAccess, a failed connection): the frame
     * is drawn, the window stays on the 3D path, the port goes back. */
    static const int unexpected[] = {16 /* BadLength */, POULSBACK_PBS1_GRABBED, -1};
    for (uint32_t i = 0; i < 3u; i++) {
        drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
        n = &drv->overlay.counters;
        ov_answer(unexpected[i]);
        CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
        CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
        CHECK(n->sgx[PB_VA_OVERLAY_FAILED] == 1u && n->sgx[PB_VA_OVERLAY_NEVER] == 1u &&
              md.calls == 2u && mxv.puts == 1u && !mxv.grabbed && ring_of(drv, win)->overlay_never);
        CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    }
}

/* The plane's window goes away; decode waits skipped for frames that would be refused; the
 * export-for-write release; the entry points' times under POULSBACK_TRACE. */
static void test_x11_overlay_takeover(void)
{
    struct mock_hw hw, hw2;
    struct pb_va_ops ops, ops2;
    struct VADriverContext ctx, ctx2;
    struct VADriverVTable vt, vt2;
    VASurfaceID sf[3], sf2[3];
    VAContextID vactx, vactx2;
    const uint32_t win = 0x400001u, win2 = 0x400002u;
    struct pb_va_driver *drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    const struct pb_va_overlay_counters *n = &drv->overlay.counters;

    /* A shown window without frames (a paused player) keeps the plane: another window's
     * frames are drawn, and the first window is asked about at most once a second. */
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS && mxv.plane_window == win);
    CHECK(ov_put(&ctx, sf[1], win2, 0) == VA_STATUS_SUCCESS);
    CHECK(ov_put(&ctx, sf[1], win2, 0) == VA_STATUS_SUCCESS);
    CHECK(n->sgx[PB_VA_OVERLAY_OTHER_WINDOW] == 2u && mxv.viewable_checks == 1u &&
          mxv.plane_window == win);
    /* Until the next check, such a frame's decode is not finished first (it is refused). */
    ov_decode(&ctx, vactx, sf[1]);
    uint32_t syncs = hw.wait_calls;
    CHECK(ov_put(&ctx, sf[1], win2, 0) == VA_STATUS_SUCCESS && hw.wait_calls == syncs);
    /* The first window is gone (destroyed, or replaced by the second on this display): at the
     * next check the plane stops there and moves to the second window. */
    mxv.hidden = win;
    mxv.now += PB_VA_OVERLAY_OWNER_CHECK_NS;
    const uint32_t stops = mxv.stops;
    CHECK(ov_put(&ctx, sf[2], win2, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.viewable_checks == 2u && mxv.stops == stops + 1u && mxv.plane_window == win2 &&
          mxv.grabs == 1u && mxv.grabbed && n->shown == 2u); /* the grab kept, not renewed */
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS && !mxv.grabbed);

    /* The same across two VA displays on one Display: the second takes the plane from the
     * first one's hidden window, under the one grab, and the first one's share ends with it.
     * When the second stops, no grab is left, and a third window gets the plane. */
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    struct pb_va_driver *drv2 = overlay_driver(&hw2, &ops2, &ctx2, &vt2, sf2, &vactx2);
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    mxv.hidden = win;
    mxv.lock = &drv2->lock;
    const uint32_t stops_before = mxv.stops;
    CHECK(ov_put(&ctx2, sf2[0], win2, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.plane_window == win2 && mxv.grabs == 1u && drv2->overlay.counters.shown == 1u);
    CHECK(vt2.vaTerminate(&ctx2) == VA_STATUS_SUCCESS && !mxv.grabbed && !mxv.plane_on);
    CHECK(mxv.stops == stops_before + 1u); /* the second's own stop, none for the first */
    mxv.lock = &drv->lock;
    const uint32_t win3 = 0x400003u;
    mxv.hidden = 0;
    CHECK(ov_put(&ctx, sf[1], win3, 0) == VA_STATUS_SUCCESS);
    CHECK(mxv.plane_window == win3 && mxv.grabbed && mxv.grabs == 2u &&
          drv->overlay.counters.shown == 2u);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS && !mxv.grabbed && !mxv.plane_on);
    /* After the takeover and the second's stop, the first one stops with nothing shown: no
     * XvStopVideo, no UngrabPort. */
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    drv2 = overlay_driver(&hw2, &ops2, &ctx2, &vt2, sf2, &vactx2);
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    mxv.hidden = win;
    mxv.lock = &drv2->lock;
    CHECK(ov_put(&ctx2, sf2[0], win2, 0) == VA_STATUS_SUCCESS && mxv.plane_window == win2);
    CHECK(vt2.vaTerminate(&ctx2) == VA_STATUS_SUCCESS && !mxv.grabbed);
    mxv.lock = &drv->lock;
    const uint32_t stops_one = mxv.stops, ungrabs_one = mxv.ungrabs;
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS && mxv.stops == stops_one);
    CHECK(mxv.ungrabs == ungrabs_one && !mxv.grabbed);
    mxv.hidden = 0;
    /* The first display stops after the takeover while the second still shows: no XvStopVideo
     * for the second's plane, and the grab stays the second's. */
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    drv2 = overlay_driver(&hw2, &ops2, &ctx2, &vt2, sf2, &vactx2);
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    mxv.hidden = win;
    mxv.lock = &drv2->lock;
    CHECK(ov_put(&ctx2, sf2[0], win2, 0) == VA_STATUS_SUCCESS && mxv.plane_window == win2);
    mxv.lock = &drv->lock;
    const uint32_t stops_two = mxv.stops;
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS && mxv.stops == stops_two);
    CHECK(mxv.grabbed && mxv.plane_on && mxv.plane_window == win2);
    mxv.lock = &drv2->lock;
    CHECK(ov_put(&ctx2, sf2[1], win2, 0) == VA_STATUS_SUCCESS && mxv.plane_on);
    CHECK(vt2.vaTerminate(&ctx2) == VA_STATUS_SUCCESS && !mxv.grabbed);
    mxv.lock = &drv->lock;
    mxv.hidden = 0;

    /* Inside the grab's retry, a frame's decode is not finished for the overlay either. */
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    mxv.grab_rc = 1;
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS && mxv.grabs == 1u);
    ov_decode(&ctx, vactx, sf[1]);
    syncs = hw.wait_calls;
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS && hw.wait_calls == syncs &&
          mxv.grabs == 1u);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);

    /* vaExportSurfaceHandle for write waits for the planes' release; for reads it does not. */
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    struct pb_va_surface *s2 = pb_va_lookup_surface(drv, sf[2]);
    CHECK(ov_put(&ctx, sf[2], win, 0) == VA_STATUS_SUCCESS);
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    mxv_pin(s2->bo.handle);
    mxv.release_on_wait = true;
    VADRMPRIMESurfaceDescriptor desc;
    CHECK(vt.vaExportSurfaceHandle(&ctx, sf[2], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                   VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                   &desc) == VA_STATUS_SUCCESS);
    CHECK(!mxv.waits && s2->overlay_shown);
    CHECK(vt.vaExportSurfaceHandle(&ctx, sf[2], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                   VA_EXPORT_SURFACE_READ_WRITE | VA_EXPORT_SURFACE_SEPARATE_LAYERS,
                                   &desc) == VA_STATUS_SUCCESS);
    CHECK(mxv.waits == 1u && !s2->overlay_shown && !mxv.pinned_count);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);

    /* A time falls in the first bin whose limit it does not pass, past 40 ms in the last. */
    static struct pb_va_driver timed;
    static const uint32_t limit_ms[PB_VA_TIME_BINS - 1u] = {1, 5, 10, 20, 40};
    for (uint32_t i = 0; i < PB_VA_TIME_BINS - 1u; i++) {
        pb_va_time_record(&timed, PB_VA_TIME_SYNC, limit_ms[i] * UINT64_C(1000000));
        CHECK(timed.times[PB_VA_TIME_SYNC].bins[i] == (i ? 2u : 1u));
        pb_va_time_record(&timed, PB_VA_TIME_SYNC, limit_ms[i] * UINT64_C(1000000) + 1u);
        CHECK(timed.times[PB_VA_TIME_SYNC].bins[i + 1u] == 1u);
    }

    /* POULSBACK_TRACE: every entry point timed, the waits inside apart. */
    setenv("POULSBACK_TRACE", "1", 1);
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx);
    unsetenv("POULSBACK_TRACE");
    CHECK(drv->trace);
    ov_decode(&ctx, vactx, sf[0]);
    mx.geometry_ms = 20; /* one of the other X round trips */
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS);
    mx.geometry_ms = 0;
    CHECK(vt.vaSyncSurface(&ctx, sf[0]) == VA_STATUS_SUCCESS);
    const struct pb_va_time_stat *t = drv->times;
    /* That wait is in its own part and not in the rest again: the parts fit into the put. */
    CHECK(t[PB_VA_TIME_PUT_X].max_ns >= UINT64_C(20000000));
    uint64_t parts = 0;
    for (uint32_t i = PB_VA_TIME_PUT_SYNC; i <= PB_VA_TIME_PUT_REST; i++)
        parts += t[i].max_ns;
    CHECK(parts <= t[PB_VA_TIME_PUT].max_ns);
    CHECK(t[PB_VA_TIME_BEGIN].count == 1u && t[PB_VA_TIME_RENDER].count == 4u &&
          t[PB_VA_TIME_END].count == 1u && t[PB_VA_TIME_SYNC].count == 1u &&
          t[PB_VA_TIME_PUT].count == 1u && t[PB_VA_TIME_PUT_SYNC].count == 1u &&
          t[PB_VA_TIME_PUT_XV].count == 1u && t[PB_VA_TIME_PUT_REST].count == 1u &&
          !t[PB_VA_TIME_END_DISPLAY].count);
    /* The first put's other X round trips (geometry, the port, the grab, the opacity, the
     * import) are one part; no other put waited, and no 3D ring had a slot to wait for. */
    CHECK(t[PB_VA_TIME_PUT_X].count == 1u && !t[PB_VA_TIME_PUT_IDLE].count &&
          !t[PB_VA_TIME_PUT_SLOT].count);
    for (uint32_t i = PB_VA_TIME_PUT_SYNC; i <= PB_VA_TIME_PUT_REST; i++)
        CHECK(t[i].max_ns <= t[PB_VA_TIME_PUT].max_ns);
    for (uint32_t i = 0; i < PB_VA_TIMES; i++) {
        uint32_t binned = 0;
        for (uint32_t b = 0; b < PB_VA_TIME_BINS; b++)
            binned += t[i].bins[b];
        CHECK(binned == t[i].count && (t[i].count || !t[i].max_ns));
    }
    /* A decode into the surface the plane shows: its display wait is timed apart. The second
     * put reaps its window's 3D ring and imports its surface. */
    CHECK(ov_put(&ctx, sf[1], win, 0) == VA_STATUS_SUCCESS);
    CHECK(t[PB_VA_TIME_PUT_SLOT].count == 1u && t[PB_VA_TIME_PUT_X].count == 2u &&
          t[PB_VA_TIME_PUT_REST].count == 2u && t[PB_VA_TIME_PUT_SYNC].count == 1u);
    ov_decode(&ctx, vactx, sf[0]);
    CHECK(t[PB_VA_TIME_END].count == 2u && t[PB_VA_TIME_END_DISPLAY].count == 1u);
    /* Each counter is printed under its own name. */
    drv->counters = (struct pb_va_counters){.refused_profile = 11u,
                                            .refused_dims = 12u,
                                            .refused_format = 13u,
                                            .refused_op = 14u,
                                            .refused_mpeg4_packets = 15u,
                                            .refused_mpeg4_gmc = 16u,
                                            .cmdbuf_grows = 17u,
                                            .picture_splits = 18u,
                                            .vpp_jobs = 19u};
    FILE *log = tmpfile();
    CHECK(log && fflush(stderr) == 0);
    const int saved = dup(STDERR_FILENO);
    CHECK(saved >= 0 && dup2(fileno(log), STDERR_FILENO) == STDERR_FILENO);
    const VAStatus ended = vt.vaTerminate(&ctx);
    CHECK(dup2(saved, STDERR_FILENO) == STDERR_FILENO && close(saved) == 0);
    CHECK(ended == VA_STATUS_SUCCESS);
    char text[4096];
    rewind(log);
    text[fread(text, 1, sizeof(text) - 1u, log)] = '\0';
    CHECK(fclose(log) == 0);
    CHECK(strstr(text, "VA refusals: profile 11, size 12, format 13, operation 14, "
                       "MPEG-4 packets 15, MPEG-4 GMC 16; command buffer grown 17, "
                       "extra submissions 18, video processing jobs 19\n"));
    drv = overlay_open(&hw, &ops, &ctx, &vt, sf, &vactx); /* untraced: nothing timed */
    CHECK(ov_put(&ctx, sf[0], win, 0) == VA_STATUS_SUCCESS && !drv->trace &&
          !drv->times[PB_VA_TIME_PUT].count);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
}

/* MSVDX HOLD fails the active job's fence with -EIO (as a decode error does) once the
 * unit reads wedged, and the kernel retains that job's BOs because the engine's access is
 * unknown. A failure observed with the unit wedged, or without an answer, leaves it unwritable for
 * every writer, whether the writer itself or an earlier call observed the fence; a failure the
 * kernel retired (CMD_FAILED: the unit stays ready) and a successful decode stay writable. */
static void test_va_writers_retained(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID sf[3];
    VAContextID vactx;
    VAImageFormat fmt = {
        .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12};
    VAImage up, der;
    VADRMPRIMESurfaceDescriptor prime;
    uint8_t *m = NULL;
    struct pb_va_driver *drv =
        mpeg2_open(&hw, &ops, &ctx, &vt, 0x8108u, POULSBO_STRIDES, sf, &vactx);
    struct pb_va_surface *s0 = pb_va_lookup_surface(drv, sf[0]);
    struct pb_va_surface *s1 = pb_va_lookup_surface(drv, sf[1]);
    struct pb_va_surface *s2 = pb_va_lookup_surface(drv, sf[2]);
    uint8_t *bo0 = (uint8_t *)s0->bo.cpu;
    const uint32_t uv0 = s0->chroma_offset;
    hw.export_fd = 42;
    CHECK(vt.vaCreateImage(&ctx, &fmt, 64, 64, &up) == VA_STATUS_SUCCESS);
    CHECK(vt.vaMapBuffer(&ctx, up.buf, (void **)&m) == VA_STATUS_SUCCESS && m);
    memset(m, 0xa5, up.data_size);
    CHECK(vt.vaUnmapBuffer(&ctx, up.buf) == VA_STATUS_SUCCESS);

    /* A decode error the kernel retired (the unit stays ready): the upload overwrites it. */
    ov_decode(&ctx, vactx, sf[0]);
    CHECK(s0->submitted);
    hw.wait_rc = -EIO;
    memset(bo0, 0x11, s0->bo.size);
    CHECK(vt.vaPutImage(&ctx, sf[0], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) == VA_STATUS_SUCCESS);
    CHECK(!s0->shared_bo->retained && s0->last_failed && bo0[0] == 0xa5u && bo0[uv0] == 0xa5u);

    /* HOLD: the same fence error while VIDEO_INFO reads the unit wedged. The upload is the
     * first observer: refused, nothing written. */
    ov_decode(&ctx, vactx, sf[0]);
    hw.info.fw_ready = false, hw.info.wedged = true;
    memset(bo0, 0x11, s0->bo.size);
    CHECK(vt.vaPutImage(&ctx, sf[0], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) ==
          VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(s0->shared_bo->retained && !s0->submitted && bo0[0] == 0x11u && bo0[uv0] == 0x11u);
    /* After the observation (submitted cleared): every writer is still refused; reads go on. */
    const uint32_t submits = hw.submit_count;
    CHECK(vt.vaPutImage(&ctx, sf[0], up.image_id, 1, 1, 2, 2, 1, 1, 2, 2) ==
          VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(vt.vaSyncSurface(&ctx, sf[0]) == VA_STATUS_ERROR_DECODING_ERROR);
    CHECK(vt.vaDeriveImage(&ctx, sf[0], &der) == VA_STATUS_SUCCESS);
    m = NULL;
    CHECK(vt.vaMapBuffer(&ctx, der.buf, (void **)&m) == VA_STATUS_ERROR_SURFACE_BUSY && !m);
    /* A read of another surface into the derived image writes this one. */
    memset(s2->bo.cpu, 0x22, s2->bo.size);
    CHECK(vt.vaGetImage(&ctx, sf[2], 0, 0, 64, 64, der.image_id) == VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(bo0[0] == 0x11u && bo0[uv0] == 0x11u);
#if VA_CHECK_VERSION(1, 21, 0)
    CHECK(vt.vaMapBuffer2(&ctx, der.buf, (void **)&m, VA_MAPBUFFER_FLAG_READ) ==
              VA_STATUS_SUCCESS &&
          m && m != bo0 && m[0] == bo0[0] && m[uv0] == bo0[uv0]);
    CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
#endif
    CHECK(vt.vaExportSurfaceHandle(&ctx, sf[0], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                   VA_EXPORT_SURFACE_WRITE_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                   &prime) == VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(vt.vaExportSurfaceHandle(&ctx, sf[0], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                   VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                   &prime) == VA_STATUS_SUCCESS);
    CHECK(ov_decode_status(&ctx, vactx, sf[0]) == VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(hw.submit_count == submits && bo0[0] == 0x11u && bo0[uv0] == 0x11u);
    /* The retention lasts: a later ready answer does not release it, and a derived image that
     * outlives its surface keeps it. */
    hw.info.fw_ready = true, hw.info.wedged = false;
    hw.wait_rc = 0;
    CHECK(vt.vaPutImage(&ctx, sf[0], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) ==
          VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(vt.vaDestroySurfaces(&ctx, &sf[0], 1) == VA_STATUS_SUCCESS);
    CHECK(vt.vaMapBuffer(&ctx, der.buf, (void **)&m) == VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(vt.vaGetImage(&ctx, sf[2], 0, 0, 64, 64, der.image_id) == VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(vt.vaDestroyImage(&ctx, der.image_id) == VA_STATUS_SUCCESS);

    /* Another call observes the failure first (vaSyncSurface), and VIDEO_INFO does not answer,
     * which counts as a HOLD: the upload that follows finds nothing submitted and is refused all
     * the same. */
    ov_decode(&ctx, vactx, sf[1]);
    hw.info.fw_ready = hw.info.present = false;
    hw.wait_rc = -EIO;
    CHECK(vt.vaSyncSurface(&ctx, sf[1]) == VA_STATUS_ERROR_DECODING_ERROR);
    CHECK(s1->shared_bo->retained && !s1->submitted);
    memset(s1->bo.cpu, 0x11, s1->bo.size);
    CHECK(vt.vaPutImage(&ctx, sf[1], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) ==
          VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(((uint8_t *)s1->bo.cpu)[0] == 0x11u);

    /* A retired surface (its decode succeeded) stays reusable: upload, then decode again. */
    hw.info.fw_ready = hw.info.present = true;
    hw.wait_rc = 0;
    ov_decode(&ctx, vactx, sf[2]);
    CHECK(vt.vaPutImage(&ctx, sf[2], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) == VA_STATUS_SUCCESS);
    CHECK(!s2->shared_bo->retained && ((uint8_t *)s2->bo.cpu)[0] == 0xa5u);
    ov_decode(&ctx, vactx, sf[2]);
    CHECK(vt.vaSyncSurface(&ctx, sf[2]) == VA_STATUS_SUCCESS && !s2->shared_bo->retained);
    CHECK(vt.vaDestroyImage(&ctx, up.image_id) == VA_STATUS_SUCCESS);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
}

/* A CMD_FAILED fails the job's fence with the unit ready, but the kernel keeps
 * the job's buffers (VIDEO_INFO CAP_RETAINED) because MSVDX may still write them until the next
 * reset. Every CPU writer is refused until VIDEO_INFO, asked again at each writer, shows
 * reset_gen moved or the unit ready with nothing retained; a HOLD seen meanwhile makes the
 * refusal permanent (the late HOLD). A decode into the surface is not refused (the kernel resets
 * before it feeds the job), and its success clears the wait. */
static void test_va_writers_reset_wait(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID sf[3];
    VAContextID vactx;
    VAImageFormat fmt = {
        .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12};
    VAImage up, der;
    VADRMPRIMESurfaceDescriptor prime;
    struct sigaction old;
    uint8_t *m = NULL;
    uint32_t probes;
    struct pb_va_driver *drv =
        mpeg2_open(&hw, &ops, &ctx, &vt, 0x8108u, POULSBO_STRIDES, sf, &vactx);
    struct pb_va_surface *s0 = pb_va_lookup_surface(drv, sf[0]);
    struct pb_va_surface *s1 = pb_va_lookup_surface(drv, sf[1]);
    struct pb_va_surface *s2 = pb_va_lookup_surface(drv, sf[2]);
    uint8_t *bo0 = (uint8_t *)s0->bo.cpu, *bo1 = (uint8_t *)s1->bo.cpu;
    hw.export_fd = 42;
    hw.info.reset_gen = 0xfffffffeu; /* the comparison survives the wrap */
    CHECK(vt.vaCreateImage(&ctx, &fmt, 64, 64, &up) == VA_STATUS_SUCCESS);
    CHECK(vt.vaMapBuffer(&ctx, up.buf, (void **)&m) == VA_STATUS_SUCCESS && m);
    memset(m, 0xa5, up.data_size);
    CHECK(vt.vaUnmapBuffer(&ctx, up.buf) == VA_STATUS_SUCCESS);

    /* The race: the fence failed (unit ready, buffers retained); the upload is refused, nothing
     * written, and so is every other writer, each asking VIDEO_INFO again. */
    ov_decode(&ctx, vactx, sf[0]);
    hw.wait_rc = -EIO;
    hw.info.reset_pending = true;
    memset(bo0, 0x11, s0->bo.size);
    CHECK(vt.vaPutImage(&ctx, sf[0], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) ==
          VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(s0->shared_bo->reset_wait && !s0->shared_bo->retained &&
          s0->shared_bo->reset_gen == 0xfffffffeu && !s0->submitted && bo0[0] == 0x11u);
    probes = hw.probe_calls;
    CHECK(vt.vaPutImage(&ctx, sf[0], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) ==
          VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(hw.probe_calls == probes + 1u);
    CHECK(vt.vaDeriveImage(&ctx, sf[0], &der) == VA_STATUS_SUCCESS);
    m = NULL;
    CHECK(vt.vaMapBuffer(&ctx, der.buf, (void **)&m) == VA_STATUS_ERROR_SURFACE_BUSY && !m);
    CHECK(vt.vaExportSurfaceHandle(&ctx, sf[0], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                   VA_EXPORT_SURFACE_READ_WRITE | VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                   &prime) == VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(vt.vaExportSurfaceHandle(&ctx, sf[0], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                   VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                   &prime) == VA_STATUS_SUCCESS);
    CHECK(hw.probe_calls == probes + 3u && bo0[0] == 0x11u);
    memset(s2->bo.cpu, 0x22, s2->bo.size);
    CHECK(vt.vaGetImage(&ctx, sf[2], 0, 0, 64, 64, der.image_id) == VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(hw.probe_calls == probes + 4u && bo0[0] == 0x11u);
    /* The reset releases the buffers: reset_gen moves (past the wrap) and the upload writes. */
    hw.info.reset_gen = 1u;
    hw.info.reset_pending = false;
    CHECK(vt.vaPutImage(&ctx, sf[0], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) == VA_STATUS_SUCCESS);
    CHECK(!s0->shared_bo->reset_wait && bo0[0] == 0xa5u);
    CHECK(vt.vaMapBuffer(&ctx, der.buf, (void **)&m) == VA_STATUS_SUCCESS && m == bo0);
    CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
    /* The copy into the derived image keeps the lock that the check was made under. */
    probe_arm(&drv->lock, bo0, s0->bo.size, &old);
    CHECK(vt.vaGetImage(&ctx, sf[2], 0, 0, 64, 64, der.image_id) == VA_STATUS_SUCCESS);
    CHECK(sigaction(SIGSEGV, &old, NULL) == 0);
    CHECK(g_probe_free == 0 && bo0[0] == 0x22u && bo0[s0->chroma_offset] == 0x22u);

    /* A moved reset_gen clears the wait even while a later failure is retained. */
    ov_decode(&ctx, vactx, sf[0]);
    hw.info.reset_pending = true;
    CHECK(vt.vaSyncSurface(&ctx, sf[0]) == VA_STATUS_ERROR_DECODING_ERROR &&
          s0->shared_bo->reset_wait);
    hw.info.reset_gen = 2u;
    CHECK(vt.vaPutImage(&ctx, sf[0], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) == VA_STATUS_SUCCESS);
    CHECK(!s0->shared_bo->reset_wait);
    /* A failure observed with nothing retained (its release is behind) never waits. */
    ov_decode(&ctx, vactx, sf[0]);
    hw.info.reset_pending = false;
    CHECK(vt.vaSyncSurface(&ctx, sf[0]) == VA_STATUS_ERROR_DECODING_ERROR &&
          !s0->shared_bo->reset_wait);

    /* The late HOLD: the fence failed with the unit ready and retaining; the unit enters HOLD
     * before the writer comes. The writer's own question sees it: refused for good, even if a
     * later answer read ready with a moved reset_gen. */
    ov_decode(&ctx, vactx, sf[1]);
    hw.info.reset_pending = true;
    CHECK(vt.vaSyncSurface(&ctx, sf[1]) == VA_STATUS_ERROR_DECODING_ERROR);
    CHECK(s1->shared_bo->reset_wait && !s1->shared_bo->retained);
    hw.info.wedged = true;
    hw.info.fw_ready = false;
    memset(bo1, 0x11, s1->bo.size);
    CHECK(vt.vaPutImage(&ctx, sf[1], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) ==
          VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(s1->shared_bo->retained && bo1[0] == 0x11u);
    hw.info.wedged = false;
    hw.info.fw_ready = true;
    hw.info.reset_gen = 3u;
    hw.info.reset_pending = false;
    CHECK(vt.vaPutImage(&ctx, sf[1], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) ==
          VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(bo1[0] == 0x11u);

    /* A decode into a waiting surface is submitted (the kernel resets first); its success
     * clears the wait without asking. */
    ov_decode(&ctx, vactx, sf[2]);
    hw.info.reset_pending = true;
    CHECK(vt.vaSyncSurface(&ctx, sf[2]) == VA_STATUS_ERROR_DECODING_ERROR &&
          s2->shared_bo->reset_wait);
    const uint32_t submits = hw.submit_count;
    CHECK(ov_decode_status(&ctx, vactx, sf[2]) == VA_STATUS_SUCCESS &&
          hw.submit_count == submits + 1u);
    hw.wait_rc = 0;
    probes = hw.probe_calls;
    CHECK(vt.vaSyncSurface(&ctx, sf[2]) == VA_STATUS_SUCCESS && !s2->shared_bo->reset_wait &&
          hw.probe_calls == probes);
    /* A derived image that outlives a waiting surface keeps the wait, asked again per map. */
    ov_decode(&ctx, vactx, sf[2]);
    hw.wait_rc = -EIO;
    CHECK(vt.vaSyncSurface(&ctx, sf[2]) == VA_STATUS_ERROR_DECODING_ERROR &&
          s2->shared_bo->reset_wait);
    CHECK(vt.vaDestroyImage(&ctx, der.image_id) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDeriveImage(&ctx, sf[2], &der) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroySurfaces(&ctx, &sf[2], 1) == VA_STATUS_SUCCESS);
    CHECK(vt.vaMapBuffer(&ctx, der.buf, (void **)&m) == VA_STATUS_ERROR_SURFACE_BUSY);
    hw.info.reset_gen = 4u;
    CHECK(vt.vaMapBuffer(&ctx, der.buf, (void **)&m) == VA_STATUS_SUCCESS && m);
    CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroyImage(&ctx, der.image_id) == VA_STATUS_SUCCESS);

    /* A failure seen while the unit is not ready, with nothing reported as retained, waits too. The
     * writer goes on when reset_gen moves or when the unit is ready. */
    for (uint32_t by_gen = 0; by_gen < 2u; ++by_gen) {
        ov_decode(&ctx, vactx, sf[0]);
        hw.info.fw_ready = false;
        hw.info.reset_pending = false;
        CHECK(vt.vaSyncSurface(&ctx, sf[0]) == VA_STATUS_ERROR_DECODING_ERROR);
        CHECK(s0->shared_bo->reset_wait && !s0->shared_bo->retained &&
              s0->shared_bo->reset_gen == hw.info.reset_gen);
        memset(bo0, 0x11, s0->bo.size);
        CHECK(vt.vaPutImage(&ctx, sf[0], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) ==
              VA_STATUS_ERROR_SURFACE_BUSY);
        CHECK(s0->shared_bo->reset_wait && bo0[0] == 0x11u);
        if (by_gen)
            ++hw.info.reset_gen;
        else
            hw.info.fw_ready = true;
        CHECK(vt.vaPutImage(&ctx, sf[0], up.image_id, 0, 0, 64, 64, 0, 0, 64, 64) ==
              VA_STATUS_SUCCESS);
        CHECK(!s0->shared_bo->reset_wait && bo0[0] == 0xa5u);
        hw.info.fw_ready = true;
    }
    CHECK(vt.vaDestroyImage(&ctx, up.image_id) == VA_STATUS_SUCCESS);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
}

static bool fd_open(int fd)
{
    return fcntl(fd, F_GETFD) != -1;
}

/* VLC 3.0's EGL converter: vaExportSurfaceHandle with flags 0 exports one plane per layer
 * as a read, and its pool probe takes vaDeriveImage + vaAcquireBufferHandle(DRM_PRIME). The
 * acquired fd is the surface's whole BO, shared by the buffer's acquires and owned by the
 * driver; acquiring waits for the surface's decode. */
static void test_va_buffer_handle(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID sf[3];
    VAContextID vactx;
    VAImageFormat fmt = {
        .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12};
    VADRMPRIMESurfaceDescriptor prime;
    VAImage der, up;
    VABufferInfo info;
    VABufferID slice;
    struct pb_va_driver *drv =
        mpeg2_open(&hw, &ops, &ctx, &vt, 0x8108u, POULSBO_STRIDES, sf, &vactx);
    struct pb_va_surface *s0 = pb_va_lookup_surface(drv, sf[0]);
    struct pb_va_surface *s1 = pb_va_lookup_surface(drv, sf[1]);
    int fd;

    /* flags 0: separate R8 + GR88 layers, one plane each, and no writer check (a retained
     * surface refuses only the WRITE export). Both layer flags stay a contradiction. */
    hw.export_fd = 42;
    s0->shared_bo->retained = true;
    CHECK(vt.vaExportSurfaceHandle(&ctx, sf[0], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2, 0u,
                                   &prime) == VA_STATUS_SUCCESS);
    CHECK(prime.num_objects == 1u && prime.objects[0].fd == 42 &&
          prime.objects[0].size == s0->bo.size && prime.num_layers == 2u);
    CHECK(prime.layers[0].drm_format == DRM_FORMAT_R8 && prime.layers[0].num_planes == 1u &&
          prime.layers[0].offset[0] == 0u && prime.layers[0].pitch[0] == s0->stride);
    CHECK(prime.layers[1].drm_format == DRM_FORMAT_GR88 && prime.layers[1].num_planes == 1u &&
          prime.layers[1].offset[0] == s0->chroma_offset && prime.layers[1].pitch[0] == s0->stride);
    CHECK(vt.vaExportSurfaceHandle(&ctx, sf[0], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                   VA_EXPORT_SURFACE_READ_WRITE,
                                   &prime) == VA_STATUS_ERROR_SURFACE_BUSY);
    CHECK(vt.vaExportSurfaceHandle(&ctx, sf[0], VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                   VA_EXPORT_SURFACE_SEPARATE_LAYERS |
                                       VA_EXPORT_SURFACE_COMPOSED_LAYERS,
                                   &prime) == VA_STATUS_ERROR_INVALID_PARAMETER);
    s0->shared_bo->retained = false;

    /* Derive + acquire: one fd of the whole BO; the image's pitches and offsets place the
     * planes. A second acquire (mem_type 0: DRM_PRIME) shares it; only the last release closes
     * it, and a release without an acquire is refused. */
    fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    hw.export_fd = fd;
    hw.export_calls = 0u;
    CHECK(vt.vaDeriveImage(&ctx, sf[0], &der) == VA_STATUS_SUCCESS);
    CHECK(der.pitches[0] == s0->stride && der.pitches[1] == s0->stride && der.offsets[0] == 0u &&
          der.offsets[1] == s0->chroma_offset && der.data_size == s0->chroma_offset * 3u / 2u);
    memset(&info, 0, sizeof(info));
    info.mem_type = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
    CHECK(vt.vaAcquireBufferHandle(&ctx, der.buf, &info) == VA_STATUS_SUCCESS);
    CHECK(info.handle == (uintptr_t)fd && info.type == VAImageBufferType &&
          info.mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME && info.mem_size == s0->bo.size &&
          hw.last_export_handle == s0->bo.handle && hw.export_calls == 1u);
    memset(&info, 0, sizeof(info));
    CHECK(vt.vaAcquireBufferHandle(&ctx, der.buf, &info) == VA_STATUS_SUCCESS);
    CHECK(info.handle == (uintptr_t)fd && hw.export_calls == 1u &&
          info.mem_type == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME);
    memset(&info, 0, sizeof(info));
    info.mem_type = VA_SURFACE_ATTRIB_MEM_TYPE_KERNEL_DRM;
    CHECK(vt.vaAcquireBufferHandle(&ctx, der.buf, &info) ==
          VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE);
    CHECK(vt.vaReleaseBufferHandle(&ctx, der.buf) == VA_STATUS_SUCCESS && fd_open(fd));
    CHECK(vt.vaReleaseBufferHandle(&ctx, der.buf) == VA_STATUS_SUCCESS && !fd_open(fd));
    CHECK(vt.vaReleaseBufferHandle(&ctx, der.buf) == VA_STATUS_ERROR_INVALID_BUFFER);

    /* Only a derived image's buffer has a BO to give. */
    CHECK(vt.vaCreateImage(&ctx, &fmt, 64, 64, &up) == VA_STATUS_SUCCESS);
    memset(&info, 0, sizeof(info));
    CHECK(vt.vaAcquireBufferHandle(&ctx, up.buf, &info) == VA_STATUS_ERROR_INVALID_BUFFER);
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, 16u, 1u, NULL, &slice) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaAcquireBufferHandle(&ctx, slice, &info) == VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE);
    CHECK(vt.vaDestroyBuffer(&ctx, slice) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroyImage(&ctx, up.image_id) == VA_STATUS_SUCCESS);

    /* Destroy order: the handle outlives its surface (the image keeps the BO) until released;
     * an image destroyed while acquired closes its fd. */
    fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    hw.export_fd = fd;
    CHECK(vt.vaAcquireBufferHandle(&ctx, der.buf, &info) == VA_STATUS_SUCCESS &&
          info.handle == (uintptr_t)fd);
    CHECK(vt.vaDestroySurfaces(&ctx, &sf[0], 1) == VA_STATUS_SUCCESS && fd_open(fd));
    memset(&info, 0, sizeof(info));
    CHECK(vt.vaAcquireBufferHandle(&ctx, der.buf, &info) == VA_STATUS_SUCCESS &&
          info.handle == (uintptr_t)fd);
    CHECK(vt.vaReleaseBufferHandle(&ctx, der.buf) == VA_STATUS_SUCCESS && fd_open(fd));
    CHECK(vt.vaDestroyImage(&ctx, der.image_id) == VA_STATUS_SUCCESS && !fd_open(fd));

    /* A surface still being decoded: derive and acquire both wait for its fence, and a timed
     * out wait exports nothing. */
    ov_decode(&ctx, vactx, sf[1]);
    CHECK(s1->submitted);
    hw.wait_rc = 1;
    CHECK(vt.vaDeriveImage(&ctx, sf[1], &der) == VA_STATUS_ERROR_TIMEDOUT && s1->submitted);
    hw.wait_rc = 0;
    CHECK(vt.vaDeriveImage(&ctx, sf[1], &der) == VA_STATUS_SUCCESS && !s1->submitted);
    ov_decode(&ctx, vactx, sf[1]);
    CHECK(s1->submitted);
    fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    hw.export_fd = fd;
    hw.export_calls = 0u;
    hw.wait_rc = 1;
    memset(&info, 0, sizeof(info));
    CHECK(vt.vaAcquireBufferHandle(&ctx, der.buf, &info) == VA_STATUS_ERROR_TIMEDOUT &&
          s1->submitted && hw.export_calls == 0u);
    CHECK(vt.vaReleaseBufferHandle(&ctx, der.buf) == VA_STATUS_ERROR_INVALID_BUFFER);
    hw.wait_rc = 0;
    CHECK(vt.vaAcquireBufferHandle(&ctx, der.buf, &info) == VA_STATUS_SUCCESS && !s1->submitted &&
          info.handle == (uintptr_t)fd && hw.export_calls == 1u);
    CHECK(vt.vaReleaseBufferHandle(&ctx, der.buf) == VA_STATUS_SUCCESS && !fd_open(fd));
    CHECK(vt.vaDestroyImage(&ctx, der.image_id) == VA_STATUS_SUCCESS);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u);
}

/* NV12 sample (R, C) of a test image plane: never the guard value 0xee. */
static uint8_t nv12_sample(uint32_t r, uint32_t c)
{
    return (uint8_t)(1u + (r * 64u + c) % 200u);
}

/* vaPutImage copies every chroma pair the copied luma columns touch. A matching
 * x phase (both odd here, with an even width) moves the full span, both endpoints included;
 * an unequal phase takes the shorter span from both rounded-down starts. Guard samples around
 * the rectangle stay. */
static void test_nv12_chroma_endpoints(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID sf[3];
    VAContextID vactx;
    VAImageFormat fmt = {
        .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12};
    VAImage im;
    uint8_t *m = NULL;
    struct pb_va_driver *drv =
        mpeg2_open(&hw, &ops, &ctx, &vt, 0x8108u, POULSBO_STRIDES, sf, &vactx);
    struct pb_va_surface *s = pb_va_lookup_surface(drv, sf[0]);
    uint8_t *y = (uint8_t *)s->bo.cpu, *uv = y + s->chroma_offset;
    const uint32_t ss = s->stride;
    CHECK(vt.vaCreateImage(&ctx, &fmt, 64, 64, &im) == VA_STATUS_SUCCESS);
    CHECK(vt.vaMapBuffer(&ctx, im.buf, (void **)&m) == VA_STATUS_SUCCESS && m);
    for (uint32_t r = 0; r < 64u; r++)
        for (uint32_t c = 0; c < 64u; c++) {
            m[im.offsets[0] + r * im.pitches[0] + c] = nv12_sample(r, c);
            if (r < 32u)
                m[im.offsets[1] + r * im.pitches[1] + c] = nv12_sample(r + 100u, c);
        }
    CHECK(vt.vaUnmapBuffer(&ctx, im.buf) == VA_STATUS_SUCCESS);

    /* Matching phase: source (3, 1), destination (5, 3), 4x2. Luma columns 5..8 touch pairs
     * 2..4 (bytes 4..9) in chroma rows 1..2, from source pairs 1..3 (bytes 2..7), rows 0..1. */
    memset(y, 0xee, (size_t)ss * 64u);
    memset(uv, 0xee, (size_t)ss * 32u);
    CHECK(vt.vaPutImage(&ctx, sf[0], im.image_id, 3, 1, 4, 2, 5, 3, 4, 2) == VA_STATUS_SUCCESS);
    for (uint32_t r = 0; r < 2u; r++) {
        for (uint32_t c = 0; c < 4u; c++)
            CHECK(y[(3u + r) * ss + 5u + c] == nv12_sample(1u + r, 3u + c));
        CHECK(y[(3u + r) * ss + 4u] == 0xeeu && y[(3u + r) * ss + 9u] == 0xeeu);
        for (uint32_t b = 0; b < 6u; b++)
            CHECK(uv[(1u + r) * ss + 4u + b] == nv12_sample(100u + r, 2u + b));
        CHECK(uv[(1u + r) * ss + 3u] == 0xeeu && uv[(1u + r) * ss + 10u] == 0xeeu);
    }
    for (uint32_t c = 4u; c < 10u; c++)
        CHECK(y[2u * ss + c] == 0xeeu && y[5u * ss + c] == 0xeeu && uv[c] == 0xeeu &&
              uv[3u * ss + c] == 0xeeu);

    /* Unequal phase, odd source: (3, 0) to (4, 0), 4x2. Source pairs 1..3, destination pairs
     * 2..3: two pairs, destination bytes 4..7 from source bytes 2..5. */
    memset(uv, 0xee, (size_t)ss * 32u);
    CHECK(vt.vaPutImage(&ctx, sf[0], im.image_id, 3, 0, 4, 2, 4, 0, 4, 2) == VA_STATUS_SUCCESS);
    for (uint32_t b = 0; b < 4u; b++)
        CHECK(uv[4u + b] == nv12_sample(100u, 2u + b));
    CHECK(uv[3] == 0xeeu && uv[8] == 0xeeu && uv[ss + 4u] == 0xeeu);
    /* Unequal phase, odd destination: (2, 0) to (5, 0), 4x2. Source pairs 1..2, destination
     * pairs 2..4: two pairs, destination bytes 4..7 from source bytes 2..5; pair 4 keeps its
     * value (no source chroma lines up with it). */
    memset(uv, 0xee, (size_t)ss * 32u);
    CHECK(vt.vaPutImage(&ctx, sf[0], im.image_id, 2, 0, 4, 2, 5, 0, 4, 2) == VA_STATUS_SUCCESS);
    for (uint32_t b = 0; b < 4u; b++)
        CHECK(uv[4u + b] == nv12_sample(100u, 2u + b));
    CHECK(uv[3] == 0xeeu && uv[8] == 0xeeu && uv[9] == 0xeeu);

    /* The readback direction shares the rule: vaGetImage at odd x = 1, width 2, lands at the
     * image's (0, 0): source pairs 0..1, destination pair 0, so one pair. */
    memset(uv, 0x33, (size_t)ss * 32u);
    for (uint32_t c = 0; c < 6u; c++)
        uv[c] = (uint8_t)(0x40u + c);
    CHECK(vt.vaGetImage(&ctx, sf[0], 1, 0, 2, 2, im.image_id) == VA_STATUS_SUCCESS);
    CHECK(vt.vaMapBuffer(&ctx, im.buf, (void **)&m) == VA_STATUS_SUCCESS && m);
    CHECK(m[im.offsets[1]] == 0x40u && m[im.offsets[1] + 1u] == 0x41u &&
          m[im.offsets[1] + 2u] == nv12_sample(100u, 2u));
    CHECK(vt.vaUnmapBuffer(&ctx, im.buf) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroyImage(&ctx, im.image_id) == VA_STATUS_SUCCESS);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
}

/* One MPEG-2 picture of N slices (rows VPOS[i]) into TARGET; the buffers are freed after the end. */
static VAStatus mpeg2_rows_decode(struct VADriverContext *ctx, VAContextID vactx,
                                  VASurfaceID target, const VAPictureParameterBufferMPEG2 *pic,
                                  const uint32_t *vpos, uint32_t n)
{
    struct VADriverVTable *vt = ctx->vtable;
    VASliceParameterBufferMPEG2 sps[8];
    uint8_t bs[128];
    VABufferID bufs[3];
    VAStatus st;
    CHECK(n <= 8u);
    memset(sps, 0, sizeof(sps));
    memset(bs, 0x55, sizeof(bs));
    for (uint32_t i = 0; i < n; ++i) {
        sps[i].slice_data_size = 16u;
        sps[i].slice_data_offset = i * 16u;
        sps[i].slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
        sps[i].macroblock_offset = 38u;
        sps[i].slice_vertical_position = vpos[i];
        sps[i].quantiser_scale_code = 4;
    }
    CHECK(vt->vaCreateBuffer(ctx, vactx, VAPictureParameterBufferType, sizeof(*pic), 1, (void *)pic,
                             &bufs[0]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateBuffer(ctx, vactx, VASliceParameterBufferType, sizeof(sps[0]), n, sps,
                             &bufs[1]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateBuffer(ctx, vactx, VASliceDataBufferType, sizeof(bs), 1, bs, &bufs[2]) ==
          VA_STATUS_SUCCESS);
    CHECK(vt->vaBeginPicture(ctx, vactx, target) == VA_STATUS_SUCCESS);
    CHECK(vt->vaRenderPicture(ctx, vactx, bufs, 3) == VA_STATUS_SUCCESS);
    st = vt->vaEndPicture(ctx, vactx);
    for (uint32_t i = 0; i < 3u; ++i)
        CHECK(vt->vaDestroyBuffer(ctx, bufs[i]) == VA_STATUS_SUCCESS);
    return st;
}

static uint16_t last_msg_last_mb(const struct mock_hw *hw)
{
    struct msvdx_message msg;
    CHECK(msvdx_message_decode(hw->last_cmdbuf + hw->last_submit.msg_offset +
                                   (hw->last_submit.msg_count - 1u) * MSVDX_RENDER_BYTES,
                               MSVDX_RENDER_BYTES, MSVDX_HOST_TO_MTX, &msg) == MSVDX_OK);
    return msg.payload.render.last_mb;
}

/* ISO/IEC 13818-2 6.3.3: an interlaced sequence has 2*ceil(h/32) macroblock rows, which differs
 * from ceil(h/16) for 360 and 720 lines (640x360 and 1280x720 interlaced pictures stopped
 * the firmware at their first picture). FFmpeg and GStreamer create every context with
 * VA_PROGRESSIVE, so the rows follow the picture: 40 lines have 3 progressive rows and 4
 * interlaced ones. */
static void test_mpeg2_interlaced_rows(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID surfs[3];
    VAContextID vactx = VA_INVALID_ID;
    VAPictureParameterBufferMPEG2 pic;
    VAIQMatrixBufferMPEG2 iq;
    VASliceParameterBufferMPEG2 unused_sps[4];
    uint8_t unused_bs[128];
    struct pb_va_driver *drv;
    static const uint32_t rows3[3] = {0u, 1u, 2u}, rows4[4] = {0u, 1u, 2u, 3u};
    static const uint32_t beyond[4] = {0u, 1u, 2u, 4u};
    uint32_t submits, refused;

    drv = mpeg2_open(&hw, &ops, &ctx, &vt, 0x8108u, POULSBO_STRIDES, surfs, &vactx);
    mpeg2_inputs(&pic, &iq, unused_sps, unused_bs);
    pic.vertical_size = 40;

    /* A progressive frame of a progressive sequence: 3 rows. */
    CHECK(mpeg2_rows_decode(&ctx, vactx, surfs[0], &pic, rows3, 3u) == VA_STATUS_SUCCESS);
    CHECK(last_msg_last_mb(&hw) == 0x0203u);
    CHECK(cmd_reg(&hw, MSVDX_BE_VEC_REG(MSVDX_VEC_MPEG2_BE_SPS0) + 4u) == 2u);

    /* An interlaced frame (progressive_frame 0): 4 rows, also in a VA_PROGRESSIVE context. */
    pic.picture_coding_extension.bits.progressive_frame = 0;
    pic.picture_coding_extension.bits.frame_pred_frame_dct = 0;
    CHECK(mpeg2_rows_decode(&ctx, vactx, surfs[0], &pic, rows4, 4u) == VA_STATUS_SUCCESS);
    CHECK(last_msg_last_mb(&hw) == 0x0303u);
    CHECK(cmd_reg(&hw, MSVDX_BE_VEC_REG(MSVDX_VEC_MPEG2_BE_SPS0) + 4u) == 3u);

    /* A progressive frame of an interlaced sequence (soft telecine): its slices reach row 3. */
    pic.picture_coding_extension.bits.progressive_frame = 1;
    CHECK(mpeg2_rows_decode(&ctx, vactx, surfs[0], &pic, rows4, 4u) == VA_STATUS_SUCCESS);
    CHECK(last_msg_last_mb(&hw) == 0x0303u);

    /* A field picture: the frame's interlaced rows. */
    pic.picture_coding_extension.bits.picture_structure = 1;
    CHECK(mpeg2_rows_decode(&ctx, vactx, surfs[0], &pic, rows3, 2u) == VA_STATUS_SUCCESS);
    CHECK(cmd_reg(&hw, MSVDX_BE_VEC_REG(MSVDX_VEC_MPEG2_BE_SPS0) + 4u) == 3u);

    /* A stream's first frame as an I field and a P field: the P field has no earlier frame. A P
     * first field needs one. */
    pic.picture_coding_extension.bits.picture_structure = 2;
    pic.picture_coding_extension.bits.is_first_field = 0;
    pic.picture_coding_type = 2;
    CHECK(mpeg2_rows_decode(&ctx, vactx, surfs[0], &pic, rows3, 2u) == VA_STATUS_SUCCESS);
    pic.forward_reference_picture = 0u; /* no surface has this ID */
    CHECK(mpeg2_rows_decode(&ctx, vactx, surfs[0], &pic, rows3, 2u) == VA_STATUS_SUCCESS);
    pic.picture_coding_extension.bits.is_first_field = 1;
    CHECK(mpeg2_rows_decode(&ctx, vactx, surfs[0], &pic, rows3, 2u) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
    pic.forward_reference_picture = VA_INVALID_SURFACE;
    CHECK(mpeg2_rows_decode(&ctx, vactx, surfs[0], &pic, rows3, 2u) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
    /* Neither a B second field nor a frame has a field of its own frame to read. */
    pic.picture_coding_extension.bits.is_first_field = 0;
    pic.picture_coding_type = 3;
    pic.backward_reference_picture = surfs[1];
    CHECK(mpeg2_rows_decode(&ctx, vactx, surfs[0], &pic, rows3, 2u) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
    pic.picture_coding_type = 2;
    pic.picture_coding_extension.bits.picture_structure = 3;
    CHECK(mpeg2_rows_decode(&ctx, vactx, surfs[0], &pic, rows3, 3u) ==
          VA_STATUS_ERROR_INVALID_SURFACE);
    pic.picture_coding_extension.bits.is_first_field = 1;
    pic.picture_coding_extension.bits.picture_structure = 1;
    /* A first P field reads the earlier frame; a second one its own frame first, then that. */
    pic.forward_reference_picture = surfs[2];
    for (uint32_t second = 0u; second < 2u; ++second) {
        const uint32_t own = pb_va_lookup_surface(drv, surfs[0])->bo.gpu_va;
        const uint32_t earlier = pb_va_lookup_surface(drv, surfs[2])->bo.gpu_va;
        uint32_t at = 0u, seen = 0u;
        pic.picture_coding_extension.bits.is_first_field = !second;
        CHECK(mpeg2_rows_decode(&ctx, vactx, surfs[0], &pic, rows3, 2u) == VA_STATUS_SUCCESS);
        for (; at + 16u <= hw.last_cmd_size && seen < 2u; at += 4u) /* past the defaults' chunk */
            seen += (rd32(hw.last_cmdbuf + at) & 0xffffu) ==
                    (((MSVDX_BE_CMD_REG(MSVDX_CMDS_REF_PIC_BASES) >> 2) << 4) |
                     MSVDX_RENDEC_CHUNK_TYPE);
        CHECK(seen == 2u && rd32(hw.last_cmdbuf + at) == (second ? own : earlier));
        CHECK(rd32(hw.last_cmdbuf + at + 8u) == (second ? earlier : own));
    }
    pic.picture_coding_extension.bits.is_first_field = 1;
    pic.picture_coding_type = 1;

    /* A field slice counts field rows: half the frame's, so row 2 is below a field's last. */
    submits = hw.submit_count;
    refused = drv->counters.refused_op;
    CHECK(mpeg2_rows_decode(&ctx, vactx, surfs[0], &pic, rows3, 3u) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(hw.submit_count == submits && drv->counters.refused_op == refused + 1u);

    /* A slice below the last row is refused before submission. */
    pic.picture_coding_extension.bits.picture_structure = 3;
    submits = hw.submit_count;
    refused = drv->counters.refused_op;
    CHECK(mpeg2_rows_decode(&ctx, vactx, surfs[0], &pic, beyond, 4u) ==
          VA_STATUS_ERROR_INVALID_PARAMETER);
    CHECK(hw.submit_count == submits && drv->counters.refused_op == refused + 1u);

    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* x264 slice-max-size streams carry up to 294 slices per 1080p picture. FFmpeg sends one
 * parameter and one data buffer per slice; a submission holds at most the kernel's max_msgs render
 * messages in a command BO of at most its max_cmd_bytes. Under limits of 128 messages and 128 KiB
 * the picture goes in several submissions, split
 * between slices: FIRST_SLICE only on the first, the slice numbering and the bitstream offsets
 * continuing across them. A kernel that takes 1024 messages and 512 KiB gets the picture in one
 * submission (its command BO grows to 256 KiB). A max_cmd_bytes that is no power of two (200000)
 * stops the BO's growth at its whole pages, 196608, and the picture splits. */
static void test_h264_many_slices(uint32_t max_msgs, uint32_t max_cmd_bytes)
{
    enum { SLICES = 300u, MBS_PER_SLICE = 12u };
    struct mock_hw hw;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VAConfigID cfg = VA_INVALID_ID;
    VASurfaceID s[2];
    VAContextID vactx = VA_INVALID_ID;
    struct h264_ref_case k;
    struct pb_va_driver *drv;
    struct pb_va_context *c;
    static VABufferID bufs[1u + 2u * SLICES];
    uint8_t bs[64];
    uint32_t i, submits, msgs = 0u, splits;

    h264_ref_case_open(&hw, &ctx, &vt, &cfg);
    drv = (struct pb_va_driver *)ctx.pDriverData;
    drv->info.max_msgs = max_msgs;
    drv->info.max_cmd_bytes = max_cmd_bytes;
    CHECK(vt.vaCreateSurfaces(&ctx, 1280, 720, VA_RT_FORMAT_YUV420, 2, s) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, cfg, 1280, 720, VA_PROGRESSIVE, s, 2, &vactx) ==
          VA_STATUS_SUCCESS);
    h264_ref_case_init(&k, s[1], s[0]);
    k.sp.num_ref_idx_l0_active_minus1 = 1u; /* the second entry names no picture */
    memset(bs, 0xaa, sizeof(bs));
    CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(k.pic), 1, &k.pic,
                            &bufs[0]) == VA_STATUS_SUCCESS);
    for (i = 0; i < SLICES; ++i) {
        k.sp.first_mb_in_slice = (uint16_t)(i * MBS_PER_SLICE);
        k.sp.slice_data_size = sizeof(bs);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceParameterBufferType, sizeof(k.sp), 1, &k.sp,
                                &bufs[1u + 2u * i]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, sizeof(bs), 1, bs,
                                &bufs[2u + 2u * i]) == VA_STATUS_SUCCESS);
    }
    submits = hw.submit_count;
    splits = drv->counters.picture_splits;
    CHECK(vt.vaBeginPicture(&ctx, vactx, s[1]) == VA_STATUS_SUCCESS);
    CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 1 + 2 * SLICES) == VA_STATUS_SUCCESS);
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(hw.last_cmd_size == (max_cmd_bytes >= 262144u ? 262144u : max_cmd_bytes & ~4095u));
    if (max_msgs >= SLICES && max_cmd_bytes >= 262144u)
        CHECK(hw.submit_count - submits == 1u);
    else
        CHECK(hw.submit_count - submits >= 2u && hw.submit_count - submits <= 8u);
    CHECK(drv->counters.picture_splits - splits == hw.submit_count - submits - 1u);
    for (i = 0; i < hw.submit_count - submits; ++i) {
        const uint32_t n = hw.log_msgs[(submits + i) % 8u];
        const uint32_t mb = msgs * MBS_PER_SLICE;
        CHECK(n > 0u && n <= max_msgs);
        CHECK(((hw.log_first_flags[(submits + i) % 8u] & MSVDX_RENDER_FLAG_FIRST_SLICE) != 0u) ==
              (i == 0u));
        CHECK(hw.log_last_flags[(submits + i) % 8u] & MSVDX_RENDER_FLAG_HOST_INT);
        CHECK(hw.log_first_mb[(submits + i) % 8u] == (((mb / 80u) << 8) | (mb % 80u)));
        msgs += n;
    }
    CHECK(msgs == SLICES);
    /* Counted once per slice, however often the picture was built. */
    c = (struct pb_va_context *)PB_VA_LOOKUP(drv, contexts, PB_VA_ID_TAG_CONTEXT, vactx);
    CHECK(c && c->missing_refs == SLICES);
    /* The last submission's first slice keeps its picture slice number (FE_SLICE0 bits 13:0). */
    {
        const uint32_t first = SLICES - hw.last_submit.msg_count;
        uint32_t want = MSVDX_FE_VEC_REG(MSVDX_VEC_H264_FE_SLICE0), w_i;
        bool found = false;
        for (w_i = 0; w_i + 1u < hw.last_cmd_size / 4u && !found; ++w_i)
            if (rd32(hw.last_cmdbuf + w_i * 4u) == want)
                found = (rd32(hw.last_cmdbuf + (w_i + 1u) * 4u) & 0x3fffu) == first;
        CHECK(found);
    }
    CHECK(pb_va_lookup_surface(drv, s[1])->submitted);
    CHECK(vt.vaSyncSurface(&ctx, s[1]) == VA_STATUS_SUCCESS);

    /* Every submission is built before the first is sent: a slice of a later one naming a
     * surface outside the DPB refuses the whole picture, nothing submitted. */
    {
        const VAPictureH264 keep = k.sp.RefPicList0[0];
        k.sp.first_mb_in_slice = (uint16_t)(250u * MBS_PER_SLICE);
        k.sp.RefPicList0[0].picture_id = 0x0dea;
        CHECK(vt.vaDestroyBuffer(&ctx, bufs[1u + 2u * 250u]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceParameterBufferType, sizeof(k.sp), 1, &k.sp,
                                &bufs[1u + 2u * 250u]) == VA_STATUS_SUCCESS);
        submits = hw.submit_count;
        CHECK(vt.vaBeginPicture(&ctx, vactx, s[1]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 1 + 2 * SLICES) == VA_STATUS_SUCCESS);
        CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_ERROR_INVALID_SURFACE);
        CHECK(hw.submit_count == submits);
        k.sp.RefPicList0[0] = keep;
        CHECK(vt.vaDestroyBuffer(&ctx, bufs[1u + 2u * 250u]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceParameterBufferType, sizeof(k.sp), 1, &k.sp,
                                &bufs[1u + 2u * 250u]) == VA_STATUS_SUCCESS);
    }

    /* A picture whose first submission fails (nothing sent) on a target whose earlier
     * picture is not synced yet keeps that picture's fence, and sync reports the refused one after
     * it, whatever the earlier one's outcome; the next picture sent starts clean. */
    submits = hw.submit_count;
    CHECK(vt.vaBeginPicture(&ctx, vactx, s[1]) == VA_STATUS_SUCCESS);
    CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 1 + 2 * SLICES) == VA_STATUS_SUCCESS);
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS && hw.submit_count > submits);
    submits = hw.submit_count;
    hw.fail_submit_at = submits + 1u;
    CHECK(vt.vaBeginPicture(&ctx, vactx, s[1]) == VA_STATUS_SUCCESS);
    CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 1 + 2 * SLICES) == VA_STATUS_SUCCESS);
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_ERROR_OPERATION_FAILED);
    CHECK(hw.submit_count == submits);
    hw.fail_submit_at = 0u;
    CHECK(vt.vaSyncSurface(&ctx, s[1]) == VA_STATUS_ERROR_DECODING_ERROR);
    CHECK(vt.vaSyncSurface(&ctx, s[1]) == VA_STATUS_ERROR_DECODING_ERROR);
    CHECK(vt.vaBeginPicture(&ctx, vactx, s[1]) == VA_STATUS_SUCCESS);
    CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 1 + 2 * SLICES) == VA_STATUS_SUCCESS);
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(vt.vaSyncSurface(&ctx, s[1]) == VA_STATUS_SUCCESS);

    /* A later submission failing leaves the picture incomplete: vaEndPicture and vaSyncSurface
     * report it although the fence of the sent submission succeeds. */
    if (max_msgs < SLICES) {
        submits = hw.submit_count;
        hw.fail_submit_at = submits + 2u;
        CHECK(vt.vaBeginPicture(&ctx, vactx, s[1]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 1 + 2 * SLICES) == VA_STATUS_SUCCESS);
        CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_ERROR_OPERATION_FAILED);
        CHECK(hw.submit_count == submits + 1u);
        CHECK(vt.vaSyncSurface(&ctx, s[1]) == VA_STATUS_ERROR_DECODING_ERROR);
        hw.fail_submit_at = 0u;

        /* Each submission replaces the target's fence: an earlier part whose job failed while
         * the last one succeeded still fails the picture (each earlier part keeps its own fence,
         * which sync reads), and the next picture starts clean. */
        for (i = 1u; i <= 2u; ++i) {
            submits = hw.submit_count;
            hw.fail_fence_at = submits + i;
            CHECK(vt.vaBeginPicture(&ctx, vactx, s[1]) == VA_STATUS_SUCCESS);
            CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 1 + 2 * SLICES) == VA_STATUS_SUCCESS);
            CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
            CHECK(hw.submit_count - submits >= 3u);
            CHECK(vt.vaSyncSurface(&ctx, s[1]) == VA_STATUS_ERROR_DECODING_ERROR);
            CHECK(pb_va_lookup_surface(drv, s[1])->last_failed);
        }
        hw.fail_fence_at = 0u;
        CHECK(vt.vaBeginPicture(&ctx, vactx, s[1]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 1 + 2 * SLICES) == VA_STATUS_SUCCESS);
        CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
        CHECK(vt.vaSyncSurface(&ctx, s[1]) == VA_STATUS_SUCCESS);

        /* An earlier part's fence that cannot be kept leaves the picture incomplete: an error,
         * never a lost one. */
        hw.transfer_rc = -EMFILE;
        submits = hw.submit_count;
        CHECK(vt.vaBeginPicture(&ctx, vactx, s[1]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 1 + 2 * SLICES) == VA_STATUS_SUCCESS);
        CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_ERROR_OPERATION_FAILED);
        CHECK(hw.submit_count == submits + 1u);
        CHECK(vt.vaSyncSurface(&ctx, s[1]) == VA_STATUS_ERROR_DECODING_ERROR);
        hw.transfer_rc = 0;
    }
    CHECK(vt.vaBeginPicture(&ctx, vactx, s[1]) == VA_STATUS_SUCCESS);
    CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 1 + 2 * SLICES) == VA_STATUS_SUCCESS);
    CHECK(vt.vaEndPicture(&ctx, vactx) == VA_STATUS_SUCCESS);
    CHECK(vt.vaSyncSurface(&ctx, s[1]) == VA_STATUS_SUCCESS);
    for (i = 0; i < 1u + 2u * SLICES; ++i)
        CHECK(vt.vaDestroyBuffer(&ctx, bufs[i]) == VA_STATUS_SUCCESS);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* MSVDX warps by one vector and a one-bit warping point count: translational GMC (one point)
 * only. A VOL declaring GMC with more points (Xvid -gmc writes three, with zoom) is refused from
 * its first picture, I-VOPs included, before submission; one point decodes with its trajectory. */
static void test_mpeg4_gmc(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    struct pb_va_driver *drv;
    VAConfigAttrib cattr = {VAConfigAttribRTFormat, VA_RT_FORMAT_YUV420};
    VAConfigID cfg = VA_INVALID_ID;
    VAContextID vactx = VA_INVALID_ID;
    VASurfaceID surfs[2];
    VAPictureParameterBufferMPEG4 pic;
    VASliceParameterBufferMPEG4 sp;
    uint8_t bs[64];
    uint32_t submits, refused, pts;

    memset(&hw, 0, sizeof(hw));
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_MPEG4;
    hw.next_va = UINT32_C(0x50000000);
    ops = make_ops(&hw);
    CHECK(pb_va_init_with_ops(&ctx, 7, &ops) == VA_STATUS_SUCCESS);
    drv = (struct pb_va_driver *)ctx.pDriverData;
    CHECK(vt.vaCreateConfig(&ctx, VAProfileMPEG4AdvancedSimple, VAEntrypointVLD, &cattr, 1, &cfg) ==
          VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateSurfaces(&ctx, 640, 368, VA_RT_FORMAT_YUV420, 2, surfs) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateContext(&ctx, cfg, 640, 368, VA_PROGRESSIVE, surfs, 2, &vactx) ==
          VA_STATUS_SUCCESS);

    memset(&pic, 0, sizeof(pic));
    pic.vop_width = 640;
    pic.vop_height = 360;
    pic.forward_reference_picture = surfs[0];
    pic.backward_reference_picture = VA_INVALID_SURFACE;
    pic.vol_fields.bits.obmc_disable = 1;
    pic.vol_fields.bits.sprite_enable = 2; /* GMC */
    pic.vol_fields.bits.sprite_warping_accuracy = 3;
    pic.vol_fields.bits.resync_marker_disable = 1;
    pic.quant_precision = 5;
    pic.vop_fields.bits.vop_coding_type = 3; /* S-VOP */
    pic.vop_fcode_forward = 1;
    pic.no_of_sprite_warping_points = 3;
    pic.sprite_trajectory_du[0] = 11; /* mpeg4-xvid-gmc-360p, its first S-VOP */
    pic.sprite_trajectory_dv[0] = -32;
    pic.sprite_trajectory_du[1] = 1;
    pic.sprite_trajectory_du[2] = -1;
    memset(&sp, 0, sizeof(sp));
    sp.slice_data_size = sizeof(bs);
    sp.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
    sp.macroblock_offset = 12;
    sp.quant_scale = 8;
    memset(bs, 0x55, sizeof(bs));

    /* Cases: three points on an S-VOP, three on an I-VOP, two points with zero later
     * trajectories, four points: all refused; then one point: decoded. Then an interlaced P-VOP and
     * a short-header one: their geometry passes the kernel's validator (mock_submit runs it). Last
     * a slice one macroblock past the picture: refused before its submission. */
    for (pts = 0; pts < 8u; ++pts) {
        VABufferID bufs[3];
        VAStatus st;
        submits = hw.submit_count;
        refused = drv->counters.refused_mpeg4_gmc;
        pic.vop_fields.bits.vop_coding_type = pts == 1u ? 0 : 3;
        if (pts == 2u) {
            pic.no_of_sprite_warping_points = 2;
            pic.sprite_trajectory_du[1] = 0;
            pic.sprite_trajectory_du[2] = 0;
        } else if (pts == 3u) {
            pic.no_of_sprite_warping_points = 4;
        } else if (pts == 4u) {
            pic.no_of_sprite_warping_points = 1;
        } else if (pts == 5u) {
            pic.vol_fields.bits.sprite_enable = 0;
            pic.no_of_sprite_warping_points = 0;
            pic.vol_fields.bits.interlaced = 1;
            sp.macroblock_number = 40u * 23u - 1u;
        } else if (pts == 6u) {
            pic.vol_fields.bits.interlaced = 0;
            pic.vol_fields.bits.short_video_header = 1;
            pic.num_macroblocks_in_gob = 40;
            pic.num_gobs_in_vop = 23;
            sp.macroblock_number = 0;
        } else if (pts == 7u) {
            pic.vol_fields.bits.short_video_header = 0;
            sp.macroblock_number = 40u * 23u;
        }
        if (pts >= 5u)
            pic.vop_fields.bits.vop_coding_type = 1;
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VAPictureParameterBufferType, sizeof(pic), 1, &pic,
                                &bufs[0]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceParameterBufferType, sizeof(sp), 1, &sp,
                                &bufs[1]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaCreateBuffer(&ctx, vactx, VASliceDataBufferType, sizeof(bs), 1, bs, &bufs[2]) ==
              VA_STATUS_SUCCESS);
        CHECK(vt.vaBeginPicture(&ctx, vactx, surfs[1]) == VA_STATUS_SUCCESS);
        CHECK(vt.vaRenderPicture(&ctx, vactx, bufs, 3) == VA_STATUS_SUCCESS);
        st = vt.vaEndPicture(&ctx, vactx);
        for (uint32_t i = 0; i < 3u; ++i)
            CHECK(vt.vaDestroyBuffer(&ctx, bufs[i]) == VA_STATUS_SUCCESS);
        if (pts < 4u) {
            CHECK(st == VA_STATUS_ERROR_DECODING_ERROR);
            CHECK(hw.submit_count == submits && drv->counters.refused_mpeg4_gmc == refused + 1u);
            continue;
        }
        if (pts == 7u) {
            CHECK(st == VA_STATUS_ERROR_INVALID_PARAMETER && hw.submit_count == submits);
            continue;
        }
        CHECK(st == VA_STATUS_SUCCESS && hw.submit_count == submits + 1u);
        if (pts == 4u) {
            const uint8_t *gmc = cmd_find(&hw, MSVDX_BE_VEC_REG(MSVDX_VEC_MPEG4_BE_GMC_X));
            const uint8_t *vop = cmd_find(&hw, MSVDX_BE_VEC_REG(MSVDX_VEC_MPEG4_BE_VOP_SPS0));
            CHECK(rd32(gmc) == 11u && rd32(gmc + 4u) == (UINT32_C(0x3fff) & (uint32_t)-32));
            /* BE_VOP_SPS1: accuracy 5:4, one warping point (bit 3), GMC enable (bit 2). */
            CHECK(rd32(vop + 4u) == ((3u << 4) | (1u << 3) | (1u << 2)));
            /* FE_VOP_SPS0: one warping point (bit 4), GMC enable (bit 3). */
            CHECK((cmd_reg(&hw, MSVDX_FE_VEC_REG(MSVDX_VEC_MPEG4_FE_VOP_SPS0)) & 0x18u) == 0x18u);
        }
    }
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u);
}

/* Staged reads: the 2D core's copy through a surface's 2D view into a write-back stage. The
 * mock's copy moves the rows on the CPU from the view's parent, so the bytes, the request (x and
 * width rounded out to 4 bytes, the surface's layout) and each outcome are checked: vaGetImage and
 * a derived read-only map through the stage (the map is the stage itself, kept for the next map
 * and parked as the spare at the buffer's end); a refusal before submission reads the WC pages and
 * keeps the stage, capacity keeps staged reads on, a lasting refusal or a failure after submission
 * turns them off (that stage is ended); POULSBACK_VA_READBACK; GMA 600's fallback is the
 * direct map. */
static struct staged_mock {
    uint32_t views, view_parent[8], view_handle[8];
    int view_rc, ctx_rc, copy_rc; /* ctx_rc: the context is refused */
    uint32_t ctx_creates, ctx_destroys, copies, stages;
    struct pb_va_copy_2d last;
} g_sm;

static int sm_view(void *user, int drm_fd, uint32_t parent, uint32_t size, struct pb_va_bo *out)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    (void)drm_fd;
    if (g_sm.view_rc)
        return g_sm.view_rc;
    CHECK(g_sm.views < 8u);
    *out = (struct pb_va_bo){.handle = ++hw->next_handle, .gpu_va = 0xd0001000u, .size = size};
    ++hw->live_bos;
    g_sm.view_parent[g_sm.views] = parent;
    g_sm.view_handle[g_sm.views++] = out->handle;
    return 0;
}

static bool sm_stage(void *user, int drm_fd, uint32_t size, struct pb_va_bo *out)
{
    ++g_sm.stages;
    return mock_bo_alloc(user, drm_fd, size, false, out);
}

static uint32_t sm_ctx(void *user, int drm_fd)
{
    (void)user, (void)drm_fd;
    ++g_sm.ctx_creates;
    return g_sm.ctx_rc ? 0u : 9u;
}

static void sm_ctx_destroy(void *user, int drm_fd, uint32_t context)
{
    (void)user, (void)drm_fd;
    CHECK(context == 9u);
    ++g_sm.ctx_destroys;
}

static uint8_t *sm_cpu(struct mock_hw *hw, uint32_t handle)
{
    for (unsigned i = 0; i < 256u; ++i)
        if (hw->recs[i].handle == handle)
            return (uint8_t *)hw->recs[i].cpu;
    return NULL;
}

static int sm_copy(void *user, int drm_fd, uint32_t context, uint32_t out_syncobj,
                   const struct pb_va_copy_2d *c)
{
    struct mock_hw *hw = (struct mock_hw *)user;
    uint8_t *src = NULL, *dst;
    (void)drm_fd;
    CHECK(context == 9u && out_syncobj && c->x % 4u == 0u && c->width % 4u == 0u);
    g_sm.last = *c;
    if (g_sm.copy_rc)
        return g_sm.copy_rc;
    for (uint32_t i = 0; i < g_sm.views; ++i)
        if (g_sm.view_handle[i] == c->src)
            src = sm_cpu(hw, g_sm.view_parent[i]);
    dst = sm_cpu(hw, c->dst);
    CHECK(src && dst);
    for (uint32_t r = c->y; r < c->y + c->height; ++r)
        memcpy(dst + (size_t)r * c->stride + c->x, src + (size_t)r * c->stride + c->x, c->width);
    for (uint32_t r = c->y / 2u; r < (c->y + c->height + 1u) / 2u; ++r)
        memcpy(dst + c->chroma_offset + (size_t)r * c->stride + c->x,
               src + c->chroma_offset + (size_t)r * c->stride + c->x, c->width);
    ++g_sm.copies;
    return 0;
}

static uint32_t g_images;
static bool image_alloc(void *user, int drm_fd, uint32_t size, struct pb_va_bo *out)
{
    ++g_images;
    return mock_bo_alloc(user, drm_fd, size, true, out);
}

/* Without a 2D core every surface is an image, and nothing else is. No view, context or 2D copy is
 * asked for, whatever POULSBACK_VA_READBACK says: the CPU reads the surface. */
static void test_without_2d_core(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    const struct pb_va_driver *drv;
    VASurfaceID surfs[2] = {VA_INVALID_SURFACE, VA_INVALID_SURFACE};
    VAImageFormat fmt = {.fourcc = VA_FOURCC_NV12};
    VAImage img, der;
    const struct pb_va_surface *s;
    uint8_t *bo, *p = NULL;
    uint32_t row, bad = 0u;

    memset(&hw, 0, sizeof(hw));
    memset(&g_sm, 0, sizeof(g_sm));
    g_images = 0u;
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x0be2u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_VC1;
    hw.info.no_2d_core = true;
    ops = make_ops(&hw);
    ops.bo_view_2d = sm_view;
    ops.bo_alloc_stage = sm_stage;
    ops.context_2d_create = sm_ctx;
    ops.context_2d_destroy = sm_ctx_destroy;
    ops.copy_2d = sm_copy;
    ops.bo_alloc_image = image_alloc;
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    CHECK(pb_va_init_with_ops(&ctx, 5, &ops) == VA_STATUS_SUCCESS);
    drv = (const struct pb_va_driver *)ctx.pDriverData;
    CHECK(!drv->read_2d && drv->skip_2d_off);
    CHECK(vt.vaCreateSurfaces(&ctx, 100, 60, VA_RT_FORMAT_YUV420, 2, surfs) == VA_STATUS_SUCCESS);
    CHECK(g_images == 2u && hw.live_bos == 2u);
    CHECK(vt.vaCreateImage(&ctx, &fmt, 100, 60, &img) == VA_STATUS_SUCCESS);
    s = pb_va_lookup_surface(ctx.pDriverData, surfs[0]);
    bo = (uint8_t *)s->bo.cpu;
    for (row = 0; row < s->bo.size; ++row)
        bo[row] = (uint8_t)(row * 13u + (row >> 9));
    CHECK(vt.vaGetImage(&ctx, surfs[0], 0, 0, 100u, 60u, img.image_id) == VA_STATUS_SUCCESS);
    CHECK(vt.vaMapBuffer(&ctx, img.buf, (void **)&p) == VA_STATUS_SUCCESS && p);
    for (row = 0; row < 60u; ++row)
        bad += memcmp(p + (size_t)row * img.pitches[0], bo + (size_t)row * s->stride, 100u) != 0;
    for (row = 0; row < 30u; ++row)
        bad += memcmp(p + img.offsets[1] + (size_t)row * img.pitches[1],
                      bo + s->chroma_offset + (size_t)row * s->stride, 100u) != 0;
    CHECK(bad == 0u);
    CHECK(vt.vaUnmapBuffer(&ctx, img.buf) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDeriveImage(&ctx, surfs[0], &der) == VA_STATUS_SUCCESS);
    CHECK(vt.vaMapBuffer(&ctx, der.buf, (void **)&p) == VA_STATUS_SUCCESS && p == bo);
    CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
#if VA_CHECK_VERSION(1, 21, 0)
    CHECK(vt.vaMapBuffer2(&ctx, der.buf, (void **)&p, VA_MAPBUFFER_FLAG_READ) ==
              VA_STATUS_SUCCESS &&
          p == bo);
    CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
#endif
    CHECK(vt.vaDestroyImage(&ctx, der.image_id) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroyImage(&ctx, img.image_id) == VA_STATUS_SUCCESS);
    CHECK(g_images == 2u && !g_sm.views && !g_sm.stages && !g_sm.ctx_creates && !g_sm.copies);
    CHECK(!drv->counters.read_2d && !drv->counters.read_2d_refused);
    CHECK(vt.vaDestroySurfaces(&ctx, surfs, 2) == VA_STATUS_SUCCESS);
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0);
}

static void test_staged_reads(void)
{
    struct mock_hw hw;
    struct pb_va_ops ops;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    struct pb_va_driver *drv;
    VASurfaceID surf = VA_INVALID_SURFACE;
    VAImageFormat fmt = {.fourcc = VA_FOURCC_NV12};
    VAImage img;
    struct pb_va_surface *s;
    uint8_t *bo, *p = NULL;
    uint32_t row, col, bad = 0u;

    CHECK(!pb_va_read_2d_default("cpu") && pb_va_read_2d_default("2d") &&
          pb_va_read_2d_default(NULL));
    memset(&hw, 0, sizeof(hw));
    memset(&g_sm, 0, sizeof(g_sm));
    hw.info.present = true;
    hw.info.fw_ready = true;
    hw.info.chip_id = 0x8108u;
    hw.info.stride_mask = POULSBO_STRIDES;
    hw.info.codec_caps = PB_VA_CAP_MPEG2;
    ops = make_ops(&hw);
    ops.bo_view_2d = sm_view;
    ops.bo_alloc_stage = sm_stage;
    ops.context_2d_create = sm_ctx;
    ops.context_2d_destroy = sm_ctx_destroy;
    ops.copy_2d = sm_copy;
    memset(&ctx, 0, sizeof(ctx));
    memset(&vt, 0, sizeof(vt));
    ctx.vtable = &vt;
    CHECK(pb_va_init_with_ops(&ctx, 5, &ops) == VA_STATUS_SUCCESS);
    drv = (struct pb_va_driver *)ctx.pDriverData;
    CHECK(drv->read_2d);
    CHECK(vt.vaCreateSurfaces(&ctx, 100, 60, VA_RT_FORMAT_YUV420, 1, &surf) == VA_STATUS_SUCCESS);
    CHECK(vt.vaCreateImage(&ctx, &fmt, 100, 60, &img) == VA_STATUS_SUCCESS);
    s = pb_va_lookup_surface(drv, surf);
    bo = (uint8_t *)s->bo.cpu;
    for (row = 0; row < s->bo.size; ++row)
        bo[row] = (uint8_t)(row * 13u + (row >> 9));

    /* vaGetImage of a box at x 5, width 7: the copy covers columns 4 to 12, the image the box. */
    CHECK(vt.vaMapBuffer(&ctx, img.buf, (void **)&p) == VA_STATUS_SUCCESS && p);
    memset(p, 0xee, img.data_size);
    CHECK(vt.vaGetImage(&ctx, surf, 5, 3, 7u, 5u, img.image_id) == VA_STATUS_SUCCESS);
    CHECK(g_sm.copies == 1u && g_sm.views == 1u && g_sm.ctx_creates == 1u && g_sm.stages == 1u);
    CHECK(g_sm.last.x == 4u && g_sm.last.width == 8u && g_sm.last.y == 3u &&
          g_sm.last.height == 5u && g_sm.last.stride == s->stride &&
          g_sm.last.chroma_offset == s->chroma_offset &&
          g_sm.last.src == s->shared_bo->view.handle);
    for (row = 0; row < 7u; ++row)
        for (col = 0; col < 100u; ++col) {
            const bool in = row < 5u && col < 7u;
            bad += p[(size_t)row * img.pitches[0] + col] !=
                   (in ? bo[(size_t)(row + 3u) * s->stride + 5u + col] : 0xeeu);
        }
    /* Chroma rows 1 to 3 (luma rows 3 to 7), pairs from column 4 to 12. */
    for (row = 0; row < 3u; ++row)
        bad += memcmp(p + img.offsets[1] + (size_t)row * img.pitches[1],
                      bo + s->chroma_offset + (size_t)(row + 1u) * s->stride + 4u, 8u) != 0;
    CHECK(bad == 0u && drv->counters.read_2d == 1u && drv->spare_stage.bo.handle);
    /* The whole surface: the parked stage serves it, the view and context are kept. */
    memset(p, 0, img.data_size);
    CHECK(vt.vaGetImage(&ctx, surf, 0, 0, 100u, 60u, img.image_id) == VA_STATUS_SUCCESS);
    CHECK(g_sm.copies == 2u && g_sm.stages == 1u && g_sm.views == 1u && g_sm.ctx_creates == 1u);
    for (row = 0; row < 60u; ++row)
        bad += memcmp(p + (size_t)row * img.pitches[0], bo + (size_t)row * s->stride, 100u) != 0;
    for (row = 0; row < 30u; ++row)
        bad += memcmp(p + img.offsets[1] + (size_t)row * img.pitches[1],
                      bo + s->chroma_offset + (size_t)row * s->stride, 100u) != 0;
    CHECK(bad == 0u);
    CHECK(vt.vaUnmapBuffer(&ctx, img.buf) == VA_STATUS_SUCCESS);

#if VA_CHECK_VERSION(1, 21, 0)
    VAImage der;
    uint8_t *map = NULL, *again = NULL;
    uint32_t stages;
    /* A derived read-only map is the stage (the spare), refreshed at each map; the buffer keeps it
     * and its end parks it again. */
    CHECK(vt.vaDeriveImage(&ctx, surf, &der) == VA_STATUS_SUCCESS);
    stages = g_sm.stages;
    CHECK(vt.vaMapBuffer2(&ctx, der.buf, (void **)&map, VA_MAPBUFFER_FLAG_READ) ==
              VA_STATUS_SUCCESS &&
          map && map != bo);
    CHECK(!drv->spare_stage.bo.handle && g_sm.stages == stages);
    for (row = 0; row < 60u; ++row)
        bad += memcmp(map + (size_t)row * s->stride, bo + (size_t)row * s->stride, 100u) != 0;
    CHECK(bad == 0u && g_sm.last.x == 0u && g_sm.last.width == 100u);
    CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
    bo[s->stride + 5u] ^= 0xffu;
    CHECK(vt.vaMapBuffer2(&ctx, der.buf, (void **)&again, VA_MAPBUFFER_FLAG_READ) ==
              VA_STATUS_SUCCESS &&
          again == map && again[s->stride + 5u] == bo[s->stride + 5u]);
    CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
    /* A write map is the surface. */
    CHECK(vt.vaMapBuffer(&ctx, der.buf, (void **)&again) == VA_STATUS_SUCCESS && again == bo);
    CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroyImage(&ctx, der.image_id) == VA_STATUS_SUCCESS);
    CHECK(drv->spare_stage.bo.cpu == map);

    /* Capacity before submission: the WC pages serve this read, staged reads stay on. */
    CHECK(vt.vaDeriveImage(&ctx, surf, &der) == VA_STATUS_SUCCESS);
    g_sm.copy_rc = -ENOSPC;
    again = NULL;
    CHECK(vt.vaMapBuffer2(&ctx, der.buf, (void **)&again, VA_MAPBUFFER_FLAG_READ) ==
              VA_STATUS_SUCCESS &&
          again && again != bo && again != map && memcmp(again, bo, 100u) == 0);
    CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
    CHECK(drv->read_2d && drv->counters.read_2d_refused == 1u);
    /* On GMA 600 a refused staged map is the surface itself (the second refusal). */
    drv->info.chip_id = 0x4102u;
    CHECK(vt.vaMapBuffer2(&ctx, der.buf, (void **)&again, VA_MAPBUFFER_FLAG_READ) ==
              VA_STATUS_SUCCESS &&
          again == bo);
    CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
    g_sm.copy_rc = 0;
    CHECK(vt.vaMapBuffer2(&ctx, der.buf, (void **)&again, VA_MAPBUFFER_FLAG_READ) ==
              VA_STATUS_SUCCESS &&
          again == map);
    CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
    drv->info.chip_id = 0x8108u;

    /* A failure after submission (the wait's -EIO) while an earlier read map is still held: staged
     * reads go off, the WC pages serve this read and later ones, and the stage stays mapped (the
     * first pointer still reads it) until the buffer's end frees it instead of parking it. */
    {
        uint8_t *first = NULL;
        const struct pb_va_buffer *dbuf;
        uint32_t live;
        CHECK(vt.vaMapBuffer2(&ctx, der.buf, (void **)&first, VA_MAPBUFFER_FLAG_READ) ==
                  VA_STATUS_SUCCESS &&
              first == map);
        live = hw.live_bos;
        hw.wait_rc = -EIO;
        again = NULL;
        CHECK(vt.vaMapBuffer2(&ctx, der.buf, (void **)&again, VA_MAPBUFFER_FLAG_READ) ==
                  VA_STATUS_SUCCESS &&
              again && again != map && memcmp(again, bo, 100u) == 0);
        hw.wait_rc = 0;
        dbuf = pb_va_lookup_buffer(drv, der.buf);
        CHECK(!drv->read_2d && drv->counters.read_2d_failed == 1u);
        CHECK(hw.live_bos == live && dbuf && dbuf->stage.failed);
        CHECK(dbuf && dbuf->stage.bo.cpu == first && memcmp(first, bo, 100u) == 0);
        CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
        CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
        /* Turned on again by hand, a failed stage is still never used. */
        drv->read_2d = true;
        stages = g_sm.copies;
        CHECK(vt.vaMapBuffer2(&ctx, der.buf, (void **)&again, VA_MAPBUFFER_FLAG_READ) ==
                  VA_STATUS_SUCCESS &&
              again != map && g_sm.copies == stages);
        CHECK(vt.vaUnmapBuffer(&ctx, der.buf) == VA_STATUS_SUCCESS);
        drv->read_2d = false;
    }
    stages = g_sm.copies;
    CHECK(vt.vaGetImage(&ctx, surf, 0, 0, 100u, 60u, img.image_id) == VA_STATUS_SUCCESS);
    CHECK(g_sm.copies == stages);
    {
        const uint32_t live = hw.live_bos;
        CHECK(vt.vaDestroyImage(&ctx, der.image_id) == VA_STATUS_SUCCESS);
        CHECK(hw.live_bos == live - 1u && drv->spare_stage.bo.cpu != map);
    }

    /* A lasting refusal before submission (EINVAL) turns them off too. */
    drv->read_2d = true;
    g_sm.copy_rc = -EINVAL;
    CHECK(vt.vaGetImage(&ctx, surf, 0, 0, 100u, 60u, img.image_id) == VA_STATUS_SUCCESS);
    CHECK(!drv->read_2d && drv->counters.read_2d_refused == 3u);
    g_sm.copy_rc = 0;
#endif
    /* After submission, a wait's time-out (1) and EFAULT (maybe queued) count as failures and turn
     * staged reads off; a refused context turns them off before any copy. */
    {
        static const int after[] = {1, -EFAULT};
        uint32_t k, failed, copies;
        for (k = 0; k < 2u; ++k) {
            drv->read_2d = true;
            failed = drv->counters.read_2d_failed;
            if (after[k] > 0)
                hw.wait_rc = after[k];
            else
                g_sm.copy_rc = after[k];
            CHECK(vt.vaGetImage(&ctx, surf, 0, 0, 100u, 60u, img.image_id) == VA_STATUS_SUCCESS);
            CHECK(!drv->read_2d && drv->counters.read_2d_failed == failed + 1u);
            hw.wait_rc = 0;
            g_sm.copy_rc = 0;
        }
        drv->read_2d = true;
        k = drv->ctx_2d;
        drv->ctx_2d = 0u;
        g_sm.ctx_rc = 1;
        copies = g_sm.copies;
        CHECK(vt.vaGetImage(&ctx, surf, 0, 0, 100u, 60u, img.image_id) == VA_STATUS_SUCCESS);
        CHECK(!drv->read_2d && g_sm.copies == copies && !drv->ctx_2d);
        g_sm.ctx_rc = 0;
        drv->ctx_2d = k;
    }
    CHECK(vt.vaDestroyImage(&ctx, img.image_id) == VA_STATUS_SUCCESS);
    CHECK(vt.vaDestroySurfaces(&ctx, &surf, 1) == VA_STATUS_SUCCESS);
    /* A refused view: capacity and another file's view (EBUSY) leave staged reads on for the next
     * read; the rest (no views, a lost device) turn them off. */
    {
        static const int view_rc[] = {-ENOSPC, -EBUSY, -EIO, -EOPNOTSUPP};
        static const bool stays[] = {true, true, false, false};
        uint32_t k;
        for (k = 0; k < 4u; ++k) {
            drv->read_2d = true;
            g_sm.view_rc = view_rc[k];
            CHECK(vt.vaCreateSurfaces(&ctx, 64, 32, VA_RT_FORMAT_YUV420, 1, &surf) ==
                  VA_STATUS_SUCCESS);
            CHECK(vt.vaCreateImage(&ctx, &fmt, 64, 32, &img) == VA_STATUS_SUCCESS);
            CHECK(vt.vaGetImage(&ctx, surf, 0, 0, 64u, 32u, img.image_id) == VA_STATUS_SUCCESS);
            CHECK(drv->read_2d == stays[k]);
            CHECK(vt.vaDestroyImage(&ctx, img.image_id) == VA_STATUS_SUCCESS);
            CHECK(vt.vaDestroySurfaces(&ctx, &surf, 1) == VA_STATUS_SUCCESS);
        }
    }
    CHECK(vt.vaTerminate(&ctx) == VA_STATUS_SUCCESS);
    CHECK(hw.live_bos == 0u && hw.live_syncobjs == 0u && g_sm.ctx_destroys == 1u);
}

/* The register words each codec packs from the picture and slice fields. The expected words are the
 * layout the driver uses, put together field by field: they show a field that is dropped or
 * shifted, not that the layout itself is right. */
#define PACK_FE(off) (MSVDX_MTX_REG_BASE + (off))
#define PACK_CMDS 0x1000u, 0x1004u, 0x1008u, 0x1400u /* picture sizes, mode, slice parameters */

static void pack_check(const struct mock_hw *hw, const char *name, const uint32_t *regs,
                       const uint32_t *want, uint32_t count)
{
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t got = cmd_reg(hw, regs[i]);
        if (got != want[i])
            fprintf(stderr, "%s: register %#x holds %#x, want %#x\n", name, regs[i], got, want[i]);
        CHECK(got == want[i]);
    }
}

/* A decoder of 64x64 surfaces for PROFILE. */
static struct pb_va_driver *pack_open(struct mock_hw *hw, struct VADriverContext *ctx,
                                      struct VADriverVTable *vt, VAProfile profile,
                                      VASurfaceID surfs[3], VAContextID *vactx)
{
    struct pb_va_ops ops;
    VAConfigID cfg = VA_INVALID_ID;
    struct pb_va_driver *drv =
        mpeg2_open(hw, &ops, ctx, vt, 0x8108u, POULSBO_STRIDES, surfs, vactx);
    drv->info.codec_caps = PB_VA_CAP_MPEG2 | PB_VA_CAP_H264 | PB_VA_CAP_MPEG4 | PB_VA_CAP_VC1;
    CHECK(vt->vaDestroyContext(ctx, *vactx) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateConfig(ctx, profile, VAEntrypointVLD, NULL, 0, &cfg) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateContext(ctx, cfg, 80, 64, 0, surfs, 3, vactx) == VA_STATUS_SUCCESS);
    return drv;
}

/* Decodes one picture into TARGET; each slice reads the same 64 bytes, its macroblocks from BIT_OFF
 * on. EXTRA is the matrices' or the bitplane's buffer, none without a size. The last slice's
 * bitstream setup must name that offset and its own copy of the bytes. */
static void pack_decode(const struct mock_hw *hw, uint32_t bit_off, struct VADriverContext *ctx,
                        VAContextID vactx, VASurfaceID target, const void *pic, size_t pic_size,
                        const void *slices, size_t slice_size, uint32_t slice_count,
                        VABufferType extra_type, const void *extra, size_t extra_size)
{
    struct VADriverVTable *vt = ctx->vtable;
    uint8_t bs[64];
    VABufferID bufs[4];
    const int count = extra_size ? 4 : 3;
    memset(bs, 0x55, sizeof(bs));
    CHECK(vt->vaCreateBuffer(ctx, vactx, VAPictureParameterBufferType, (unsigned)pic_size, 1,
                             (void *)pic, &bufs[0]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateBuffer(ctx, vactx, VASliceParameterBufferType, (unsigned)slice_size,
                             slice_count, (void *)slices, &bufs[1]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaCreateBuffer(ctx, vactx, VASliceDataBufferType, sizeof(bs), 1, bs, &bufs[2]) ==
          VA_STATUS_SUCCESS);
    if (extra_size)
        CHECK(vt->vaCreateBuffer(ctx, vactx, extra_type, (unsigned)extra_size, 1, (void *)extra,
                                 &bufs[3]) == VA_STATUS_SUCCESS);
    CHECK(vt->vaBeginPicture(ctx, vactx, target) == VA_STATUS_SUCCESS);
    CHECK(vt->vaRenderPicture(ctx, vactx, bufs, count) == VA_STATUS_SUCCESS);
    CHECK(vt->vaEndPicture(ctx, vactx) == VA_STATUS_SUCCESS);
    for (int i = 0; i < count; ++i)
        CHECK(vt->vaDestroyBuffer(ctx, bufs[i]) == VA_STATUS_SUCCESS);
    const struct pb_va_context *c = pack_context((struct pb_va_driver *)ctx->pDriverData, vactx);
    check_bitstream(hw, cmd_find(hw, MSVDX_CMD_SR_SETUP),
                    pack_ring_va(hw, c->bs_ring) + (slice_count - 1u) * 64u, sizeof(bs), bit_off);
}

static void pack_close(struct mock_hw *hw, struct VADriverContext *ctx)
{
    CHECK(ctx->vtable->vaTerminate(ctx) == VA_STATUS_SUCCESS);
    CHECK(hw->live_bos == 0u && hw->live_syncobjs == 0u);
}

static void test_mpeg2_packing(void)
{
    static const uint32_t regs[] = {
        PACK_FE(0x0e0cu), PACK_FE(0x0e10u), PACK_FE(0x0e14u), /* PPS0, PPS1, slice */
        0x0e50u,          0x0e54u,          0x0e58u,
        0x0e5cu,          0x0e60u,          0x0e64u, /* SPS0, 1, PPS0 to 2, slice */
        PACK_CMDS,
    };
    enum { WORDS = sizeof(regs) / sizeof(regs[0]) };
    /* The P picture has a second slice in the row of its first. The last two are one frame's
     * fields: a P field after an I field. */
    static const struct {
        const char *name;
        struct {
            uint8_t target, fwd, bwd, refs[2]; /* 3: none */
        } surface;
        struct {
            uint8_t type, structure, first_field, dc_precision;
        } pic;
        struct {
            uint8_t tff, frame_dct, concealment, q_type, intra_vlc, alternate;
        } flag;
        uint16_t f_code;
        struct {
            uint8_t count, row, qscale;
        } slice;
        uint32_t want[WORDS];
    } cases[] = {
        {"MPEG-2 P frame",
         {0, 1, 3, {1, 0}},
         {2, 3, 1, 1},
         {1, 0, 1, 0, 1, 0},
         0x1234u,
         {2, 2, 21},
         {0x00000077u, 0x00021234u, 0x00550000u, 0x00000003u, 0x00000002u, 0x00000040u, 0x00001234u,
          0x0000002fu, 0x00000055u, 0x0002f03fu, 0x0002f03fu, 0x04133000u, 0x00000009u}},
        {"MPEG-2 B top field",
         {0, 1, 2, {2, 1}},
         {3, 1, 1, 2},
         {0, 1, 1, 0, 0, 1},
         0x5678u,
         {1, 1, 10},
         {0x0000029au, 0x00035678u, 0x102a0000u, 0x00000003u, 0x00000003u, 0x00000288u, 0x00005678u,
          0x00000035u, 0x0000202au, 0x0003f03fu, 0x0003f03fu, 0x04133000u, 0x00000002u}},
        {"MPEG-2 I top field",
         {0, 3, 3, {0, 0}},
         {1, 1, 1, 3},
         {0, 0, 0, 1, 1, 1},
         0x9abcu,
         {1, 0, 30},
         {0x000003c3u, 0x00019abcu, 0x101e0000u, 0x00000003u, 0x00000003u, 0x000001c8u, 0x00009abcu,
          0x00000011u, 0x0000201eu, 0x0003f03fu, 0x0003f03fu, 0x04133000u, 0x00000000u}},
        {"MPEG-2 P bottom field",
         {0, 1, 3, {0, 1}},
         {2, 2, 0, 0},
         {1, 1, 0, 1, 0, 0},
         0xdef1u,
         {1, 1, 17},
         {0x0000012cu, 0x0002def1u, 0x10310000u, 0x00000003u, 0x00000003u, 0x00000300u, 0x0000def1u,
          0x0000002au, 0x0000e031u, 0x0003f03fu, 0x0003f03fu, 0x04133000u, 0x00000005u}},
    };
    struct mock_hw hw;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID s[4];
    VAContextID vactx = VA_INVALID_ID;
    struct pb_va_driver *drv = pack_open(&hw, &ctx, &vt, VAProfileMPEG2Main, s, &vactx);

    s[3] = VA_INVALID_SURFACE;
    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        VAPictureParameterBufferMPEG2 pic = {
            .horizontal_size = 64,
            .vertical_size = 48,
            .forward_reference_picture = s[cases[i].surface.fwd],
            .backward_reference_picture = s[cases[i].surface.bwd],
            .picture_coding_type = cases[i].pic.type,
            .f_code = cases[i].f_code,
        };
        VASliceParameterBufferMPEG2 sp[2] = {{
            .slice_data_size = 64u,
            .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
            .macroblock_offset = 38u,
            .slice_vertical_position = cases[i].slice.row,
            .quantiser_scale_code = cases[i].slice.qscale,
        }};
        const VASurfaceID refs[2] = {s[cases[i].surface.refs[0]], s[cases[i].surface.refs[1]]};
        sp[1] = sp[0];
        pic.picture_coding_extension.bits.intra_dc_precision = cases[i].pic.dc_precision & 3u;
        pic.picture_coding_extension.bits.picture_structure = cases[i].pic.structure & 3u;
        pic.picture_coding_extension.bits.top_field_first = cases[i].flag.tff & 1u;
        pic.picture_coding_extension.bits.frame_pred_frame_dct = cases[i].flag.frame_dct & 1u;
        pic.picture_coding_extension.bits.concealment_motion_vectors =
            cases[i].flag.concealment & 1u;
        pic.picture_coding_extension.bits.q_scale_type = cases[i].flag.q_type & 1u;
        pic.picture_coding_extension.bits.intra_vlc_format = cases[i].flag.intra_vlc & 1u;
        pic.picture_coding_extension.bits.alternate_scan = cases[i].flag.alternate & 1u;
        pic.picture_coding_extension.bits.progressive_frame = cases[i].pic.structure == 3u;
        pic.picture_coding_extension.bits.is_first_field = cases[i].pic.first_field & 1u;
        pack_decode(&hw, 38u, &ctx, vactx, s[cases[i].surface.target], &pic, sizeof(pic), sp,
                    sizeof(sp[0]), cases[i].slice.count, VAIQMatrixBufferType, NULL, 0u);
        pack_check(&hw, cases[i].name, regs, cases[i].want, WORDS);
        check_ref_bases(&hw, drv, refs, 2u, s[cases[i].surface.target]);
    }
    pack_close(&hw, &ctx);
}

static void test_mpeg4_packing(void)
{
    static const uint32_t regs[] = {
        /* SPS0, VOP SPS0, VOP PPS0, slice */
        PACK_FE(0x0e00u),
        PACK_FE(0x0e04u),
        PACK_FE(0x0e08u),
        PACK_FE(0x0e10u),
        /* SPS0, 1, VOP SPS0, 1, VOP PPS0 */
        0x0e50u,
        0x0e54u,
        0x0e58u,
        0x0e5cu,
        0x0e60u,
        /* slice, TRB, TRD */
        0x0e70u,
        0x0e74u,
        0x0e78u,
        PACK_CMDS,
    };
    enum { WORDS = sizeof(regs) / sizeof(regs[0]) };
    static const uint32_t gmc_regs[2] = {0x0e68u, 0x0e6cu};
    static const uint32_t short_regs[2] = {PACK_FE(0x0e0cu), 0x0e64u}; /* PICSH_PPS0 */
    static const VAPictureParameterBufferMPEG4 base = {.vop_width = 64, .vop_height = 48};
    static const struct {
        const char *name;
        uint32_t mb, quant;
        const uint32_t *more_regs;
        uint32_t more[2]; /* their words */
        uint32_t want[WORDS];
    } cases[] = {
        {"MPEG-4 P-VOP",
         6u,
         0x55u,
         NULL,
         {0u},
         {0x00000203u, 0x000004e0u, 0x0d790000u, 0x00154082u, 0x00000002u, 0x00000182u, 0x00000005u,
          0x00000010u, 0x00000575u, 0x00000082u, 0x00001122u, 0x00003344u, 0x0002f03fu, 0x0002f03fu,
          0x04243000u, 0x00430009u}},
        {"MPEG-4 S-VOP",
         9u,
         0x1a3u,
         gmc_regs,
         {0x0123u, 0x3dccu},
         {0x00000203u, 0x00000538u, 0x118f0000u, 0x0068c101u, 0x00000002u, 0x00000182u, 0x00000003u,
          0x0000002cu, 0x0000018fu, 0x00000101u, 0x00000055u, 0x00000066u, 0x0002f03fu, 0x0002f03fu,
          0x04243000u, 0x0045000bu}},
        {"MPEG-4 B-VOP",
         3u,
         9u,
         NULL,
         {0u},
         {0x00000203u, 0x00000481u, 0x1ad60000u, 0x00024003u, 0x00000002u, 0x00000182u, 0x00000000u,
          0x00000031u, 0x000002dau, 0x00000003u, 0x00000708u, 0x0000090au, 0x0002f03fu, 0x0002f03fu,
          0x04243800u, 0x0006000au}},
        {"MPEG-4 short header, top field first",
         0u,
         12u,
         short_regs,
         {0x0107u, 0x0001u},
         {0x00000603u, 0x000004a0u, 0x00210000u, 0x00030000u, 0x00000006u, 0x00000182u, 0x00000000u,
          0x00000000u, 0x00000029u, 0x00000000u, 0x00000001u, 0x00000002u, 0x0002f03fu, 0x0002f03fu,
          0x04243000u, 0x00000009u}},
        {"MPEG-4 short header, alternate scan",
         0u,
         12u,
         short_regs,
         {0x0107u, 0x0001u},
         {0x00000603u, 0x000004a0u, 0x00210000u, 0x00030000u, 0x00000006u, 0x00000182u, 0x00000000u,
          0x00000000u, 0x00000031u, 0x00000000u, 0x00000001u, 0x00000002u, 0x0002f03fu, 0x0002f03fu,
          0x04243000u, 0x00000009u}},
    };
    VAPictureParameterBufferMPEG4 pics[5] = {base, base, base, base, base};
    struct mock_hw hw;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID s[3];
    VAContextID vactx = VA_INVALID_ID;
    struct pb_va_driver *drv = pack_open(&hw, &ctx, &vt, VAProfileMPEG4AdvancedSimple, s, &vactx);

    pics[0].vol_fields.bits.quant_type = 1;
    pics[0].vol_fields.bits.quarter_sample = 1;
    pics[0].vol_fields.bits.sprite_warping_accuracy = 1;
    pics[0].vop_fields.bits.vop_coding_type = 1;
    pics[0].vop_fields.bits.backward_reference_vop_coding_type = 1;
    pics[0].vop_fields.bits.vop_rounding_type = 1;
    pics[0].vop_fields.bits.intra_dc_vlc_thr = 6;
    pics[0].vop_fields.bits.alternate_vertical_scan_flag = 1;
    pics[0].quant_precision = 7;
    pics[0].vop_fcode_forward = 3;
    pics[0].vop_fcode_backward = 5;
    pics[0].TRB = 0x1122;
    pics[0].TRD = 0x3344;

    pics[1].vol_fields.bits.obmc_disable = 1;
    pics[1].vol_fields.bits.quarter_sample = 1;
    pics[1].vol_fields.bits.sprite_enable = 2;
    pics[1].vol_fields.bits.sprite_warping_accuracy = 2;
    pics[1].no_of_sprite_warping_points = 1;
    pics[1].sprite_trajectory_du[0] = 0x123;
    pics[1].sprite_trajectory_dv[0] = -0x234;
    pics[1].vop_fields.bits.vop_coding_type = 3;
    pics[1].vop_fields.bits.backward_reference_vop_coding_type = 2;
    pics[1].vop_fields.bits.vop_rounding_type = 1;
    pics[1].vop_fields.bits.intra_dc_vlc_thr = 3;
    pics[1].vop_fields.bits.top_field_first = 1;
    pics[1].quant_precision = 9;
    pics[1].vop_fcode_forward = 4;
    pics[1].vop_fcode_backward = 1;
    pics[1].TRB = 0x55;
    pics[1].TRD = 0x66;

    pics[2].vol_fields.bits.interlaced = 1;
    pics[2].vol_fields.bits.sprite_warping_accuracy = 3;
    pics[2].vop_fields.bits.vop_coding_type = 2;
    pics[2].vop_fields.bits.backward_reference_vop_coding_type = 3;
    pics[2].vop_fields.bits.vop_rounding_type = 1; /* not a B-VOP's: packed as 0 */
    pics[2].vop_fields.bits.intra_dc_vlc_thr = 5;
    pics[2].vop_fields.bits.alternate_vertical_scan_flag = 1;
    pics[2].vop_fields.bits.top_field_first = 1;
    pics[2].quant_precision = 4;
    pics[2].vop_fcode_forward = 6;
    pics[2].vop_fcode_backward = 2;
    pics[2].TRB = 0x0708;
    pics[2].TRD = 0x090a;

    pics[3].vol_fields.bits.short_video_header = 1;
    pics[3].num_macroblocks_in_gob = 4;
    pics[3].num_gobs_in_vop = 3;
    pics[3].vop_fields.bits.vop_coding_type = 1;
    pics[3].vop_fields.bits.top_field_first = 1;
    pics[3].quant_precision = 5;
    pics[3].vop_fcode_forward = 1;
    pics[3].TRB = 1;
    pics[3].TRD = 2;
    pics[4] = pics[3];
    pics[4].vop_fields.bits.top_field_first = 0;
    pics[4].vop_fields.bits.alternate_vertical_scan_flag = 1;

    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const bool b_vop = pics[i].vop_fields.bits.vop_coding_type == 2u;
        /* The one decoded last comes first: a B-VOP's backward reference. */
        const VASurfaceID refs[2] = {b_vop ? s[2] : s[1], b_vop ? s[1] : s[0]};
        const VASliceParameterBufferMPEG4 sp = {
            .slice_data_size = 64u,
            .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
            .macroblock_offset = 12u,
            .macroblock_number = cases[i].mb,
            .quant_scale = (int32_t)cases[i].quant,
        };
        pics[i].vol_fields.bits.resync_marker_disable = 1;
        pics[i].forward_reference_picture = s[1];
        pics[i].backward_reference_picture = b_vop ? s[2] : VA_INVALID_SURFACE;
        pack_decode(&hw, 12u, &ctx, vactx, s[0], &pics[i], sizeof(pics[i]), &sp, sizeof(sp), 1u,
                    VAIQMatrixBufferType, NULL, 0u);
        pack_check(&hw, cases[i].name, regs, cases[i].want, WORDS);
        if (cases[i].more_regs)
            pack_check(&hw, cases[i].name, cases[i].more_regs, cases[i].more, 2u);
        check_ref_bases(&hw, drv, refs, 2u, s[0]);
        CHECK(cmd_reg(&hw, 0x0eecu) == pb_va_lookup_surface(drv, s[0])->colocated_bo.gpu_va);
        CHECK(cmd_reg(&hw, 0x0ef8u) == pb_va_lookup_surface(drv, refs[0])->colocated_bo.gpu_va);
    }
    pack_close(&hw, &ctx);
}

static void test_h264_packing(void)
{
    static const uint32_t regs[] = {
        PACK_FE(0x0a00u), PACK_FE(0x0a04u), PACK_FE(0x0a08u), /* SPS0, PPS0, current picture */
        PACK_FE(0x0a0cu), PACK_FE(0x0a10u), PACK_FE(0x0a18u), /* slice words 0 to 2 */
        0x0af0u,          0x1024u,                            /* long-term flags, denominators */
        0x1400u,          0x1000u,          0x1004u,
        0x1008u,          /* slice parameters, sizes, mode */
        PACK_FE(0x080cu), /* entropy decoder */
    };
    enum { WORDS = sizeof(regs) / sizeof(regs[0]) };
    static const uint32_t be_regs[5] = {0x0ad8u, 0x0adcu, 0x0ae0u, 0x0ae4u, 0x0ae8u};
    /* Entries 0 and 1 of the weights and, 32 words on, of the offsets: luma, then Cb and Cr. */
    static const uint32_t weight_a[4] = {0x1200u, 0x1204u, 0x1280u, 0x1284u};
    static const uint32_t weight_b[4] = {0x1300u, 0x1304u, 0x1380u, 0x1384u};
    static const uint32_t want_a[4] = {0x000c040bu, 0x07f7fc15u, 0x00030201u, 0x00fafbfcu};
    static const uint32_t want_b[4] = {0x0084401fu, 0x07d3ec29u, 0x00090807u, 0x00f4f5f6u};
    static const VAProfile profiles[] = {VAProfileH264High, VAProfileH264Main, VAProfileH264High,
                                         VAProfileH264ConstrainedBaseline};
    static const char *const names[] = {"H.264 P frame", "H.264 B frame", "H.264 P bottom field",
                                        "H.264 I MBAFF frame"};
    static const uint32_t want[][WORDS] = {
        {0x00003b03u, 0x071b0002u, 0x000b0208u, 0x9d598001u, 0x01025001u, 0x00060000u, 0x00000002u,
         0x00000063u, 0x00821d59u, 0x0002f03fu, 0x0002f03fu, 0x04211000u, 0x00000011u},
        {0x00041703u, 0x15090104u, 0x000b0200u, 0xa4aa4000u, 0x00019c20u, 0x00010000u, 0x00000001u,
         0x00000025u, 0x000424aau, 0x0002f03fu, 0x0002f03fu, 0x04111000u, 0x00000009u},
        {0x00003203u, 0x0c030207u, 0x0007010bu, 0x06150000u, 0x01035c00u, 0x00070000u, 0x00000000u,
         0x00000041u, 0x00880615u, 0x0003f03fu, 0x0003f03fu, 0x04211000u, 0x00000011u},
        {0x00040e03u, 0x021f0001u, 0x000f0304u, 0x2fecc000u, 0x02017c00u, 0x00050000u, 0x00000000u,
         0x00000072u, 0x00002fecu, 0x0003f03fu, 0x0003f03fu, 0x04011000u, 0x00000001u},
    };
    struct mock_hw hw;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VAIQMatrixBufferH264 iq;

    memset(&iq, 20, sizeof(iq));
    for (uint32_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        VASurfaceID s[3];
        VAContextID vactx = VA_INVALID_ID;
        struct h264_ref_case k;
        VASliceParameterBufferH264 sp[2];
        VAPictureParameterBufferH264 *p = &k.pic;

        struct pb_va_driver *drv = pack_open(&hw, &ctx, &vt, profiles[i], s, &vactx);
        h264_ref_case_init(&k, s[0], s[1]);
        p->picture_width_in_mbs_minus1 = 3;
        p->picture_height_in_mbs_minus1 = i < 2u ? 2 : 3;
        p->num_ref_frames = 2;
        p->ReferenceFrames[1] = p->ReferenceFrames[0];
        p->ReferenceFrames[1].picture_id = s[2];
        p->seq_fields.bits.frame_mbs_only_flag = i < 2u;
        p->pic_fields.bits.entropy_coding_mode_flag = i == 1u || i == 2u;
        k.sp.RefPicList0[1] = p->ReferenceFrames[1];
        for (uint32_t e = 0; e < 2u; ++e)
            for (uint32_t c = 0; c < 2u; ++c) {
                const int16_t sign = e ? -1 : 1;
                k.sp.luma_weight_l0[e] = e ? 21 : 11;
                k.sp.chroma_weight_l0[e][c] = (int16_t)(sign * (int16_t)(2u + c));
                k.sp.luma_offset_l0[e] = e ? -4 : 1;
                k.sp.chroma_offset_l0[e][c] = (int16_t)(e ? -5 - (int)c : 2 + (int)c);
                k.sp.luma_weight_l1[e] = e ? 41 : 31;
                k.sp.chroma_weight_l1[e][c] = (int16_t)(e ? -10 - 2 * (int)c : 32 + (int)c);
                k.sp.luma_offset_l1[e] = e ? -10 : 7;
                k.sp.chroma_offset_l1[e][c] = (int16_t)(e ? -11 - (int)c : 8 + (int)c);
            }
        switch (i) {
        case 0: /* the second of two slices */
            p->seq_fields.bits.MinLumaBiPredSize8x8 = 1;
            p->pic_fields.bits.constrained_intra_pred_flag = 1;
            p->pic_fields.bits.weighted_pred_flag = 1;
            p->pic_init_qp_minus26 = 3;
            p->chroma_qp_index_offset = -5;
            p->second_chroma_qp_index_offset = 7;
            p->ReferenceFrames[1].flags = VA_PICTURE_H264_LONG_TERM_REFERENCE;
            k.sp.slice_qp_delta = -9;
            k.sp.direct_spatial_mv_pred_flag = 1;
            k.sp.disable_deblocking_filter_idc = 1;
            k.sp.slice_alpha_c0_offset_div2 = -3;
            k.sp.slice_beta_offset_div2 = 5;
            k.sp.cabac_init_idc = 2;
            k.sp.num_ref_idx_l0_active_minus1 = 1;
            k.sp.first_mb_in_slice = 6;
            k.sp.luma_log2_weight_denom = 3;
            k.sp.chroma_log2_weight_denom = 6;
            break;
        case 1:
            p->CurrPic.flags = 0;
            p->seq_fields.bits.direct_8x8_inference_flag = 1;
            p->pic_fields.bits.weighted_bipred_idc = 1;
            p->pic_init_qp_minus26 = -7;
            p->chroma_qp_index_offset = 9;
            p->second_chroma_qp_index_offset = -11;
            p->ReferenceFrames[0].flags = VA_PICTURE_H264_LONG_TERM_REFERENCE;
            k.sp.slice_type = 1;
            k.sp.slice_qp_delta = 20;
            k.sp.direct_spatial_mv_pred_flag = 1;
            k.sp.disable_deblocking_filter_idc = 2;
            k.sp.slice_alpha_c0_offset_div2 = 4;
            k.sp.slice_beta_offset_div2 = -6;
            k.sp.cabac_init_idc = 1;
            k.sp.num_ref_idx_l1_active_minus1 = 1;
            k.sp.RefPicList1[0] = p->ReferenceFrames[1];
            k.sp.RefPicList1[1] = p->ReferenceFrames[0];
            k.sp.first_mb_in_slice = 1;
            k.sp.luma_log2_weight_denom = 5;
            k.sp.chroma_log2_weight_denom = 2;
            break;
        case 2:
            p->CurrPic.flags |= VA_PICTURE_H264_BOTTOM_FIELD;
            p->pic_fields.bits.field_pic_flag = 1;
            p->pic_fields.bits.transform_8x8_mode_flag = 1;
            p->pic_fields.bits.constrained_intra_pred_flag = 1;
            p->pic_fields.bits.weighted_bipred_idc = 2;
            p->pic_init_qp_minus26 = -1;
            p->chroma_qp_index_offset = 3;
            p->second_chroma_qp_index_offset = 12;
            k.sp.slice_qp_delta = -2;
            k.sp.slice_alpha_c0_offset_div2 = 6;
            k.sp.slice_beta_offset_div2 = 1;
            k.sp.first_mb_in_slice = 7;
            k.sp.luma_log2_weight_denom = 1;
            k.sp.chroma_log2_weight_denom = 4;
            break;
        default: /* the client's scaling lists do not count below High */
            p->CurrPic.flags = 0;
            p->seq_fields.bits.mb_adaptive_frame_field_flag = 1;
            p->seq_fields.bits.MinLumaBiPredSize8x8 = 1;
            p->seq_fields.bits.direct_8x8_inference_flag = 1;
            p->pic_fields.bits.transform_8x8_mode_flag = 1;
            p->pic_init_qp_minus26 = 2;
            p->chroma_qp_index_offset = -1;
            p->second_chroma_qp_index_offset = 2;
            k.sp.slice_type = 2;
            k.sp.slice_qp_delta = 3;
            k.sp.disable_deblocking_filter_idc = 2;
            k.sp.slice_alpha_c0_offset_div2 = -1;
            k.sp.slice_beta_offset_div2 = -2;
            k.sp.cabac_init_idc = 3;
            k.sp.first_mb_in_slice = 5;
            k.sp.luma_log2_weight_denom = 2;
            k.sp.chroma_log2_weight_denom = 7;
            break;
        }
        sp[0] = sp[1] = k.sp;
        if (!i)
            sp[0].first_mb_in_slice = 2;
        pack_decode(&hw, 24u, &ctx, vactx, s[0], p, sizeof(*p), sp, sizeof(sp[0]), i ? 1u : 2u,
                    VAIQMatrixBufferType, &iq, sizeof(iq));
        pack_check(&hw, names[i], regs, want[i], WORDS);
        pack_check(&hw, names[i], be_regs, want[i], 5u);
        /* What a later B picture's co-located word takes from this one: field and MBAFF. */
        CHECK(pb_va_lookup_surface(drv, s[0])->h264_col_pic_params == (i == 2u   ? 0x10u
                                                                       : i == 3u ? 0x4u
                                                                                 : 0u));
        if (i < 2u)
            pack_check(&hw, names[i], weight_a, want_a, i ? 1u : 4u);
        if (i == 1u)
            pack_check(&hw, names[i], weight_b, want_b, 4u);
        pack_close(&hw, &ctx);
    }
}

/* What only an H.264 B slice sends: the picture order counts, the co-located picture's word and
 * base, both reference lists, list 0 by reference, and the weights, with implicit bi-prediction. */
static void test_h264_b_packing(void)
{
    static const struct {
        const char *name;
        bool field;          /* a bottom field, else a frame */
        bool col_bottom;     /* field: list 1's first entry is a bottom field */
        int32_t cur_poc[2];  /* top and bottom */
        int32_t ref1_poc[2]; /* the second reference's, list 1's first entry */
        uint32_t col_pic0;
        uint32_t list0, list1;        /* four entries each: the slot, 0x80 for a bottom field */
        uint32_t by_slot0, by_slot16; /* the list 0 index of slots 0 to 3, and of their bottoms */
    } cases[] = {
        {"field, co-located bottom",
         true,
         true,
         {10, 11},
         {20, 23},
         0x11u,
         0xff000180u,
         0xffff0081u,
         0xffff0102u,
         0xffffff00u},
        {"field, co-located top",
         true,
         false,
         {10, 11},
         {20, 23},
         0x10u,
         0xff000180u,
         0xffff8001u,
         0xffff0102u,
         0xffffff00u},
        {"frame, bottom nearer",
         false,
         false,
         {10, 11},
         {20, 17},
         0x11u,
         0xffff0001u,
         0xffff0001u,
         0xffff0001u,
         0xffffffffu},
        {"frame, top nearer",
         false,
         false,
         {10, 11},
         {17, 20},
         0x10u,
         0xffff0001u,
         0xffff0001u,
         0xffff0001u,
         0xffffffffu},
        {"frame, between the reference's fields", /* the smaller current count decides */
         false,
         false,
         {10, 20},
         {12, 19},
         0x10u,
         0xffff0001u,
         0xffff0001u,
         0xffff0001u,
         0xffffffffu},
    };
    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const uint32_t bottom = cases[i].field ? VA_PICTURE_H264_BOTTOM_FIELD : 0u;
        const uint32_t top = cases[i].field ? VA_PICTURE_H264_TOP_FIELD : 0u;
        struct mock_hw hw;
        struct VADriverContext ctx;
        struct VADriverVTable vt;
        VASurfaceID s[3];
        VAContextID vactx = VA_INVALID_ID;
        struct h264_ref_case k;
        struct pb_va_driver *drv = pack_open(&hw, &ctx, &vt, VAProfileH264High, s, &vactx);
        struct pb_va_surface *col = pb_va_lookup_surface(drv, s[2]);

        h264_ref_case_init(&k, s[0], s[1]);
        k.pic.picture_width_in_mbs_minus1 = 3;
        k.pic.picture_height_in_mbs_minus1 = 3;
        k.pic.num_ref_frames = 2;
        k.pic.seq_fields.bits.frame_mbs_only_flag = 0;
        k.pic.seq_fields.bits.direct_8x8_inference_flag = 1;
        k.pic.pic_fields.bits.field_pic_flag = cases[i].field;
        k.pic.pic_fields.bits.weighted_bipred_idc = 2;
        k.pic.CurrPic.flags = bottom;
        k.pic.CurrPic.TopFieldOrderCnt = cases[i].cur_poc[0];
        k.pic.CurrPic.BottomFieldOrderCnt = cases[i].cur_poc[1];
        k.pic.ReferenceFrames[0].TopFieldOrderCnt = -4;
        k.pic.ReferenceFrames[0].BottomFieldOrderCnt = 5;
        k.pic.ReferenceFrames[1] = k.pic.ReferenceFrames[0];
        k.pic.ReferenceFrames[1].picture_id = s[2];
        k.pic.ReferenceFrames[1].TopFieldOrderCnt = cases[i].ref1_poc[0];
        k.pic.ReferenceFrames[1].BottomFieldOrderCnt = cases[i].ref1_poc[1];
        col->h264_col_pic_params = 0x10u; /* decoded as fields */

        k.sp.slice_type = 1;
        for (uint32_t e = 0; e < 3u; ++e) {
            k.sp.RefPicList0[e] = k.pic.ReferenceFrames[cases[i].field ? e & 1u : e ? 0u : 1u];
            k.sp.RefPicList1[e] = k.pic.ReferenceFrames[e ? 0u : 1u];
        }
        if (cases[i].field) { /* the first reference's bottom, the second's top, the first's top */
            k.sp.RefPicList0[0].flags |= bottom;
            k.sp.RefPicList0[1].flags |= top;
            k.sp.RefPicList0[2].flags |= top;
            k.sp.RefPicList1[0].flags |= cases[i].col_bottom ? bottom : top;
            k.sp.RefPicList1[1].flags |= cases[i].col_bottom ? top : bottom;
        }
        k.sp.num_ref_idx_l0_active_minus1 = cases[i].field ? 2 : 1;
        k.sp.num_ref_idx_l1_active_minus1 = 1;
        k.sp.luma_weight_l0[0] = 11;
        k.sp.luma_weight_l1[0] = 31;
        pack_decode(&hw, 24u, &ctx, vactx, s[0], &k.pic, sizeof(k.pic), &k.sp, sizeof(k.sp), 1u,
                    VAIQMatrixBufferType, NULL, 0u);

        const uint32_t regs[] = {
            0x0a50u, 0x0a54u, 0x0a58u, 0x0a5cu, 0x0a60u, 0x0a64u, /* order counts */
            0x0af4u, 0x0af8u,                                     /* co-located picture */
            0x0afcu, 0x0b00u, 0x0b0cu,                            /* list 0 by reference */
            0x0b1cu, 0x0b3cu,                                     /* list 1, list 0 */
            0x1200u, 0x1300u,                                     /* weights */
        };
        const uint32_t want[] = {
            (uint32_t)cases[i].cur_poc[0],
            (uint32_t)cases[i].cur_poc[1],
            0x1fffcu,
            5u,
            (uint32_t)cases[i].ref1_poc[0],
            (uint32_t)cases[i].ref1_poc[1],
            cases[i].col_pic0,
            col->colocated_bo.gpu_va,
            cases[i].by_slot0,
            0xffffffffu,
            cases[i].by_slot16,
            cases[i].list1,
            cases[i].list0,
            11u,
            31u,
        };
        CHECK(col->colocated_bo.gpu_va);
        pack_check(&hw, cases[i].name, regs, want, sizeof(regs) / sizeof(regs[0]));
        pack_close(&hw, &ctx);
    }
}

static void test_vc1_packing(void)
{
    static const uint32_t regs[] = {
        PACK_FE(0x0c00u), PACK_FE(0x0c04u), PACK_FE(0x0c08u), /* SPS0, PPS0, PPS1 */
        PACK_FE(0x0c0cu), PACK_FE(0x0c10u), PACK_FE(0x0c14u), /* PPS2, MVD_LITE0, 1 */
        0x0c50u,          0x0c54u,          0x0c58u,          /* SPS0 to 2 */
        0x0c60u,          0x0c64u,          0x0c68u,          /* PPS2, PPS0, PPS1 */
        0x0c6cu,          0x0c70u,          0x0c74u,
        0x0c78u,          0x0c7cu,          0x0c80u, /* MVD0 to 5 */
        0x1000u,          0x1004u,          0x1008u, /* picture sizes, mode */
        0x1020u,          0x1030u,          0x1034u, /* intensity now and before, range map */
        0x1400u,          PACK_FE(0x080cu),          /* slice parameters, entropy decoder */
    };
    enum { WORDS = sizeof(regs) / sizeof(regs[0]) };
    /* In decode order: a picture's reference words hold its anchors' coding mode and field order.
     * The B pictures' references are the last two anchors. */
    static const struct {
        const char *name;
        uint8_t target, fwd, bwd; /* surfaces; 3: none */
        uint8_t col_cur, col_ref; /* of the parameter bases */
        uint32_t row;
        VAPictureParameterBufferVC1 pic;
        uint32_t want[WORDS];
    } cases[] = {
        {"VC-1 P frame",
         0u,
         1u,
         3u,
         0u,
         1u,
         2u,
         {.sequence_fields.bits = {.profile = 3, .interlace = 1, .syncmarker = 1},
          .entrypoint_fields.bits.loopfilter = 1,
          .fast_uvmc_flag = 1,
          .range_mapping_fields.bits = {.luma_flag = 1, .luma = 5, .chroma = 2},
          .picture_fields.bits.picture_type = 1,
          .raw_coding.flags.mv_type_mb = 1,
          .bitplane_present.flags.bp_skip_mb = 1,
          .reference_fields.bits.num_reference_pictures = 1,
          .mv_fields.bits = {.mv_mode = VAMvMode1MvHalfPel,
                             .mv_mode2 = VAMvModeMixedMv,
                             .extended_mv_range = 3,
                             .extended_dmv_flag = 1,
                             .extended_dmv_range = 1},
          .pic_quantizer_fields.bits = {.dquant = 1,
                                        .quantizer = 1,
                                        .half_qp = 1,
                                        .pic_quantizer_scale = 7,
                                        .pic_quantizer_type = 1,
                                        .dq_profile = 1,
                                        .dq_sb_edge = 1,
                                        .dq_db_edge = 2,
                                        .alt_pic_quantizer = 11},
          .transform_fields.bits = {.frame_level_transform_type = 1,
                                    .transform_ac_codingset_idx1 = 1,
                                    .transform_ac_codingset_idx2 = 2}},
         {0x00000005u, 0x00182044u, 0x080a6402u, 0x02678b44u, 0x40fc00bcu, 0x40238000u, 0x0000000bu,
          0x00000002u, 0x00000003u, 0x00000000u, 0x00002500u, 0x0000e759u, 0x00000000u, 0x00000000u,
          0x000000fcu, 0x000000bcu, 0x00000002u, 0x00001047u, 0x0002f03fu, 0x0002f03fu, 0x04221007u,
          0x00000000u, 0x0000002du, 0x00000000u, 0x0001c009u, 0x00000012u}},
        {"VC-1 P interlaced frame",
         1u,
         0u,
         3u,
         1u,
         0u,
         1u,
         {.sequence_fields.bits = {.profile = 3, .interlace = 1, .overlap = 1},
          .fast_uvmc_flag = 1,
          .range_mapping_fields.bits = {.luma_flag = 1, .luma = 2, .chroma = 4},
          .picture_fields.bits = {.picture_type = 1, .frame_coding_mode = 1},
          .raw_coding.flags.skip_mb = 1,
          .reference_fields.bits = {.reference_distance = 6, .reference_field_pic_indicator = 1},
          .mv_fields.bits = {.four_mv_switch = 1,
                             .extended_mv_flag = 1,
                             .extended_mv_range = 2,
                             .extended_dmv_range = 3},
          .pic_quantizer_fields.bits = {.dquant = 2,
                                        .quantizer = 1,
                                        .pic_quantizer_scale = 19,
                                        .pic_quantizer_type = 1,
                                        .dq_frame = 1,
                                        .dq_profile = 2,
                                        .dq_sb_edge = 3,
                                        .dq_db_edge = 1,
                                        .alt_pic_quantizer = 21},
          .transform_fields.bits = {.variable_sized_transform_flag = 1,
                                    .frame_level_transform_type = 2,
                                    .transform_ac_codingset_idx1 = 2}},
         {0x00000003u, 0x00182026u, 0x00230808u, 0x03b37598u, 0x00fc00bcu, 0x40198000u, 0x00000007u,
          0x00000002u, 0x00000003u, 0x00000000u, 0x00007c04u, 0x00007361u, 0x00000000u, 0x00000000u,
          0x000000fcu, 0x000000bcu, 0x00000001u, 0x00003033u, 0x0002f03fu, 0x0002f03fu, 0x04221e13u,
          0x00000000u, 0x0000004au, 0x00000000u, 0x00018009u, 0x00000012u}},
        {"VC-1 B top field",
         2u,
         0u,
         1u,
         0u,
         1u,
         1u,
         {.sequence_fields.bits = {.profile = 3, .overlap = 1},
          .entrypoint_fields.bits.loopfilter = 1,
          .range_mapping_fields.bits = {.luma_flag = 1, .luma = 7},
          .b_picture_fraction = 10,
          .rounding_control = 1,
          .picture_fields.bits = {.picture_type = 4,
                                  .frame_coding_mode = 2,
                                  .top_field_first = 1,
                                  .is_first_field = 1},
          .raw_coding.flags.skip_mb = 1,
          .bitplane_present.flags = {.bp_direct_mb = 1, .bp_forward_mb = 1},
          .reference_fields.bits = {.reference_distance_flag = 1, .reference_distance = 9},
          .mv_fields.bits = {.mv_mode = VAMvMode1MvHalfPelBilinear, .mv_mode2 = VAMvMode1MvHalfPel},
          .pic_quantizer_fields.bits = {.dquant = 3,
                                        .quantizer = 1,
                                        .half_qp = 1,
                                        .pic_quantizer_scale = 5,
                                        .pic_quantizer_type = 1,
                                        .dq_frame = 1,
                                        .dq_sb_edge = 2,
                                        .dq_db_edge = 3,
                                        .alt_pic_quantizer = 6},
          .transform_fields.bits = {.mb_level_transform_type_flag = 1,
                                    .frame_level_transform_type = 3,
                                    .transform_ac_codingset_idx1 = 1}},
         {0x00000000u, 0x0018102bu, 0x14215d40u, 0x02e5e604u, 0x00fc00bcu, 0x42428000u, 0x00000000u,
          0x00000001u, 0x00000003u, 0x00000020u, 0x00003d57u, 0x00006532u, 0x00000107u, 0x000000d7u,
          0x000000fcu, 0x000000bcu, 0x00000001u, 0x00002485u, 0x0002f03fu, 0x0003f03fu, 0x04221c05u,
          0x00000000u, 0x0000000fu, 0x00000000u, 0x00404002u, 0x00000012u}},
        {"VC-1 P second field",
         0u,
         1u,
         3u,
         0u,
         1u,
         0u,
         {.sequence_fields.bits = {.profile = 3, .overlap = 1},
          .entrypoint_fields.bits.loopfilter = 1,
          .fast_uvmc_flag = 1,
          .range_mapping_fields.bits = {.luma_flag = 1, .luma = 1, .chroma = 6},
          .rounding_control = 1,
          .picture_fields.bits = {.picture_type = 3, .frame_coding_mode = 2},
          .reference_fields.bits = {.reference_distance_flag = 1, .reference_distance = 3},
          .mv_fields.bits = {.mv_mode = VAMvModeMixedMv,
                             .mv_mode2 = VAMvMode1MvHalfPelBilinear,
                             .extended_mv_flag = 1,
                             .extended_mv_range = 1,
                             .extended_dmv_flag = 1,
                             .extended_dmv_range = 2},
          .pic_quantizer_fields.bits = {.dquant = 1,
                                        .quantizer = 1,
                                        .pic_quantizer_scale = 3,
                                        .dq_profile = 3,
                                        .dq_sb_edge = 1,
                                        .dq_db_edge = 2,
                                        .dq_binary_level = 1,
                                        .alt_pic_quantizer = 17},
          .transform_fields.bits.frame_level_transform_type = 1},
         {0x00000000u, 0x00181007u, 0x00032401u, 0x016311e0u, 0x40fc00bcu, 0x00c48000u, 0x0000000eu,
          0x00000001u, 0x00000003u, 0x0000002bu, 0x00001a07u, 0x00014369u, 0x00000000u, 0x00000000u,
          0x000000fcu, 0x000000bcu, 0x00000000u, 0x00002189u, 0x0002f03fu, 0x0003f03fu, 0x04221c03u,
          0x00000000u, 0x00000069u, 0x00000000u, 0x0041c001u, 0x00000012u}},
        {"VC-1 B frame",
         2u,
         0u,
         1u,
         0u,
         1u,
         1u,
         {.sequence_fields.bits.profile = 3,
          .range_mapping_fields.bits = {.chroma_flag = 1, .chroma = 3},
          .b_picture_fraction = 17,
          .picture_fields.bits.picture_type = 2,
          .raw_coding.flags.forward_mb = 1,
          .bitplane_present.flags.bp_direct_mb = 1,
          .reference_fields.bits = {.num_reference_pictures = 1,
                                    .reference_field_pic_indicator = 1},
          .mv_fields.bits.mv_mode2 = VAMvMode1MvHalfPelBilinear,
          .pic_quantizer_fields.bits = {.quantizer = 1, .pic_quantizer_scale = 12},
          .transform_fields.bits = {.frame_level_transform_type = 2,
                                    .transform_ac_codingset_idx1 = 2}},
         {0x00000000u, 0x00182028u, 0x04802a20u, 0x000c0018u, 0x00fc00bcu, 0x40318000u, 0x00000000u,
          0x00000002u, 0x00000003u, 0x0000002cu, 0x00001488u, 0x00004c0au, 0x00000000u, 0x00000020u,
          0x000000fcu, 0x000000bcu, 0x00000001u, 0x00001063u, 0x0002f03fu, 0x0002f03fu, 0x0422100cu,
          0x00000000u, 0x000000b0u, 0x00000000u, 0x0001000au, 0x00000012u}},
        {"VC-1 I frame",
         2u,
         3u,
         3u,
         2u,
         2u,
         2u,
         {.sequence_fields.bits = {.profile = 3, .overlap = 1},
          .conditional_overlap_flag = 2,
          .range_mapping_fields.bits = {.chroma_flag = 1, .chroma = 5},
          .raw_coding.flags.field_tx = 1,
          .bitplane_present.flags = {.bp_ac_pred = 1, .bp_overflags = 1},
          .pic_quantizer_fields.bits = {.quantizer = 1, .pic_quantizer_scale = 6},
          .transform_fields.bits = {.mb_level_transform_type_flag = 1,
                                    .frame_level_transform_type = 3,
                                    .transform_ac_codingset_idx1 = 1,
                                    .transform_ac_codingset_idx2 = 2}},
         {0x00000000u, 0x00182040u, 0x1840000cu, 0x00060006u, 0x00fc00bcu, 0x40018000u, 0x00000000u,
          0x00000002u, 0x00000003u, 0x00000000u, 0x00004400u, 0x00004600u, 0x00000000u, 0x00000000u,
          0x000000fcu, 0x000000bcu, 0x00000002u, 0x00004003u, 0x0002f03fu, 0x0002f03fu, 0x04221706u,
          0x00000000u, 0x000000d0u, 0x00000000u, 0x00010008u, 0x00000012u}},
        {"VC-1 P field, intensity",
         1u,
         0u,
         3u,
         1u,
         0u,
         0u,
         {.sequence_fields.bits.profile = 3,
          .luma_scale = 0x35,
          .luma_shift = 0x0f,
          .luma_scale2 = 0x1e,
          .luma_shift2 = 0x2d,
          .picture_fields.bits = {.picture_type = 3,
                                  .frame_coding_mode = 2,
                                  .top_field_first = 1,
                                  .is_first_field = 1},
          .reference_fields.bits = {.reference_distance_flag = 1, .reference_distance = 16},
          .mv_fields.bits = {.mv_mode = VAMvModeIntensityCompensation,
                             .mv_mode2 = VAMvMode1MvHalfPelBilinear},
          .pic_quantizer_fields.bits = {.quantizer = 1, .pic_quantizer_scale = 9}},
         {0x00000000u, 0x00181007u, 0x00042000u, 0x00090010u, 0x40fc00bcu, 0x44028000u, 0x00000000u,
          0x00000001u, 0x00000003u, 0x0000003cu, 0x00000406u, 0x00004989u, 0x00000000u, 0x00000000u,
          0x000000fcu, 0x000000bcu, 0x00000000u, 0x00002805u, 0x0002f03fu, 0x0003f03fu, 0x04221809u,
          0x00b5e3f5u, 0x00000000u, 0x00000000u, 0x00060001u, 0x00000012u}},
        {"VC-1 Main P frame",
         2u,
         0u,
         3u,
         2u,
         0u,
         1u,
         {.sequence_fields.bits = {.profile = 1, .rangered = 1},
          .entrypoint_fields.bits.loopfilter = 1,
          .range_reduction_frame = 1,
          .luma_scale = 0x2a,
          .luma_shift = 0x11,
          .picture_fields.bits.picture_type = 1,
          .mv_fields.bits.mv_mode = VAMvModeIntensityCompensation,
          .pic_quantizer_fields.bits = {.dquant = 1,
                                        .quantizer = 1,
                                        .pic_quantizer_scale = 31,
                                        .dq_profile = 2,
                                        .dq_sb_edge = 1,
                                        .dq_db_edge = 2},
          .transform_fields.bits = {.variable_sized_transform_flag = 1,
                                    .mb_level_transform_type_flag = 1}},
         {0x00000002u, 0x00182024u, 0x00041000u, 0x017f0090u, 0x40fc00bcu, 0x40010000u, 0x00000000u,
          0x00000002u, 0x00000003u, 0x0000003cu, 0x00000400u, 0x00005f81u, 0x00000000u, 0x00000000u,
          0x000000fcu, 0x000000bcu, 0x00000001u, 0x00000002u, 0x0002f03fu, 0x0002f03fu, 0x0412101fu,
          0x0000046au, 0x00000000u, 0x00000000u, 0x000f4009u, 0x0000000au}},
    };
    struct mock_hw hw;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID s[4];
    VAContextID vactx = VA_INVALID_ID;
    struct pb_va_driver *drv = pack_open(&hw, &ctx, &vt, VAProfileVC1Advanced, s, &vactx);
    const uint8_t planes[6] = {0};

    s[3] = VA_INVALID_SURFACE;
    for (uint32_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        VAPictureParameterBufferVC1 pic = cases[i].pic;
        const VASliceParameterBufferVC1 sp = {
            .slice_data_size = 64u,
            .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
            .macroblock_offset = 16u,
            .slice_vertical_position = cases[i].row,
        };
        const uint32_t target = cases[i].target;
        const VASurfaceID refs[3] = {s[target], s[cases[i].fwd < 3u ? cases[i].fwd : target],
                                     s[cases[i].bwd < 3u ? cases[i].bwd : target]};
        /* A second field's parameters follow its 8 macroblocks' in the next page. */
        const uint32_t second = pic.picture_fields.bits.frame_coding_mode == 2u &&
                                        !pic.picture_fields.bits.is_first_field
                                    ? 4096u
                                    : 0u;
        if (pic.sequence_fields.bits.profile == 1u) {
            VAConfigID cfg = VA_INVALID_ID;
            CHECK(vt.vaDestroyContext(&ctx, vactx) == VA_STATUS_SUCCESS);
            CHECK(vt.vaCreateConfig(&ctx, VAProfileVC1Main, VAEntrypointVLD, NULL, 0, &cfg) ==
                  VA_STATUS_SUCCESS);
            CHECK(vt.vaCreateContext(&ctx, cfg, 64, 64, 0, s, 3, &vactx) == VA_STATUS_SUCCESS);
        }
        pic.coded_width = 64;
        pic.coded_height = 48;
        pic.forward_reference_picture = s[cases[i].fwd];
        pic.backward_reference_picture = s[cases[i].bwd];
        pic.inloop_decoded_picture = VA_INVALID_SURFACE;
        pack_decode(&hw, 16u, &ctx, vactx, s[target], &pic, sizeof(pic), &sp, sizeof(sp), 1u,
                    VABitPlaneBufferType, planes, pic.bitplane_present.value ? sizeof(planes) : 0u);
        pack_check(&hw, cases[i].name, regs, cases[i].want, WORDS);
        if (!pic.picture_fields.bits.picture_type) { /* the I frame's VLC tables, copy by copy */
            const struct pb_va_context *c = pack_context(drv, vactx);
            const struct msvdx_vc1_vlc_pic vlc = {.pquant = 6, .acfrm = 1, .acfrm2 = 2};
            struct msvdx_vc1_vlc_plan plan;
            uint8_t cb[MSVDX_VC1_VLC_SLOTS];
            CHECK(msvdx_vlc_vc1_select(&vlc, cb) && msvdx_vlc_vc1_plan(c->vc1_vlc, cb, &plan));
            const uint8_t *cmd = cmd_find(&hw, MSVDX_CMD_SLLDMA) - 4u * plan.copy_count;
            for (uint32_t n = 0; n < plan.copy_count; ++n)
                check_dma(&hw, cmd + 4u * (n + 1u), c->vlc_bo.gpu_va + plan.copy[n].src * 2u,
                          0x3000u + plan.copy[n].ram * 4u, plan.copy[n].words);
        }
        CHECK(cmd_reg(&hw, PACK_FE(0x0c18u)) == /* the bitplanes */
              pack_ring_va(&hw, pack_context(drv, vactx)->vc1_bp_ring));
        check_ref_bases(&hw, drv, refs, 3u, s[target]);
        CHECK(cmd_reg(&hw, 0x0cecu) ==
              pb_va_lookup_surface(drv, s[cases[i].col_cur])->colocated_bo.gpu_va + second);
        CHECK(cmd_reg(&hw, 0x0cf8u) ==
              pb_va_lookup_surface(drv, s[cases[i].col_ref])->colocated_bo.gpu_va + second);
    }
    pack_close(&hw, &ctx);
}

/* What a VC-1 picture takes from an earlier one: the intensity compensation of its anchor's fields,
 * and in Main profile a reference with the other range reduction. */
static void test_vc1_reference_packing(void)
{
    static const struct {
        VAProfile profile;
        uint8_t type, fcm; /* VA-API's */
        bool first, intensity, rangered;
        uint8_t target, fwd, bwd; /* surfaces; 3: none */
        uint32_t want_scale;      /* 0x1034 */
        uint32_t want_fields;     /* 0x1400 bits 27:24 */
        uint32_t want_mode;       /* 0x1400 bits 21:17 */
    } steps[] = {
        /* A top-field-first pair with both fields compensated, its second field, and the second
         * field of a B pair after it. */
        {VAProfileVC1Advanced, 3u, 2u, true, true, false, 1u, 0u, 3u, 0u, 0u, 3u},
        {VAProfileVC1Advanced, 3u, 2u, false, false, false, 1u, 0u, 3u,
         (0x2du << 18) | (0x1eu << 12), 2u << 2, 0u},
        {VAProfileVC1Advanced, 4u, 2u, false, false, false, 2u, 0u, 1u, (0x0fu << 6) | 0x35u, 1u,
         0u},
        {VAProfileVC1Main, 0u, 0u, true, false, true, 0u, 3u, 3u, 0u, 0u, 0u},
        {VAProfileVC1Main, 1u, 0u, true, false, false, 1u, 0u, 3u, 0u, 0u, 2u << 2},
        {VAProfileVC1Main, 2u, 0u, true, false, false, 2u, 0u, 1u, 0u, 0u, 2u << 2},
        {VAProfileVC1Main, 1u, 0u, true, false, true, 0u, 1u, 3u, 0u, 0u, 1u << 2},
        {VAProfileVC1Main, 2u, 0u, true, false, false, 2u, 1u, 0u, 0u, 0u, 1u << 2},
    };
    struct mock_hw hw;
    struct VADriverContext ctx;
    struct VADriverVTable vt;
    VASurfaceID s[4];
    VAContextID vactx = VA_INVALID_ID;

    for (uint32_t i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
        const VASliceParameterBufferVC1 sp = {
            .slice_data_size = 64u,
            .slice_data_flag = VA_SLICE_DATA_FLAG_ALL,
            .macroblock_offset = 16u,
        };
        if (!i || steps[i].profile != steps[i - 1u].profile) {
            if (i)
                pack_close(&hw, &ctx);
            (void)pack_open(&hw, &ctx, &vt, steps[i].profile, s, &vactx);
            s[3] = VA_INVALID_SURFACE;
        }
        VAPictureParameterBufferVC1 pic = {
            .forward_reference_picture = s[steps[i].fwd],
            .backward_reference_picture = s[steps[i].bwd],
            .inloop_decoded_picture = VA_INVALID_SURFACE,
            .coded_width = 64,
            .coded_height = 64,
            .b_picture_fraction = 1,
            .range_reduction_frame = steps[i].rangered,
            .luma_scale = 0x35,
            .luma_shift = 0x0f,
            .luma_scale2 = 0x1e,
            .luma_shift2 = 0x2d,
        };
        pic.sequence_fields.bits.profile = steps[i].profile == VAProfileVC1Main ? 1u : 3u;
        pic.sequence_fields.bits.rangered = steps[i].profile == VAProfileVC1Main;
        pic.picture_fields.bits.picture_type = steps[i].type & 7u;
        pic.picture_fields.bits.frame_coding_mode = steps[i].fcm & 7u;
        pic.picture_fields.bits.top_field_first = 1u;
        pic.picture_fields.bits.is_first_field = steps[i].first;
        pic.mv_fields.bits.mv_mode =
            steps[i].intensity ? VAMvModeIntensityCompensation : VAMvMode1Mv;
        pic.mv_fields.bits.mv_mode2 = VAMvMode1Mv;
        pic.pic_quantizer_fields.bits.pic_quantizer_scale = 4u;
        pack_decode(&hw, 16u, &ctx, vactx, s[steps[i].target], &pic, sizeof(pic), &sp, sizeof(sp),
                    1u, VABitPlaneBufferType, NULL, 0u);
        CHECK(cmd_reg(&hw, 0x1034u) == steps[i].want_scale);
        CHECK(((cmd_reg(&hw, 0x1400u) >> 24) & 15u) == steps[i].want_fields);
        CHECK(((cmd_reg(&hw, 0x1400u) >> 17) & 31u) == steps[i].want_mode);
    }
    pack_close(&hw, &ctx);
}

int main(void)
{
    test_stride_buckets();
    test_fail_closed_init();
    test_chip_profiles();
    test_full_va_lifecycle_and_100_cycles();
    test_libva2_vtable_contract();
    test_mpeg2_end_picture_e2e();
    test_mpeg2_destroy_after_render();
    test_mpeg2_slice_offset_bound();
    test_mpeg2_destroy_pending_surface();
    test_h264_end_picture_e2e();
    test_h264_field_and_mbaff_slices();
    test_h264_unknown_reference();
    test_h264_scaling_lists();
    test_h264_stable_dpb_slots();
    test_h264_dynamic_pool();
    test_h264_many_slices(POULSBACK_VIDEO_SUBMIT_MAX_MSGS, POULSBACK_VIDEO_SUBMIT_MAX_CMD_BYTES);
    test_h264_many_slices(1024u, PB_VA_CMDBUF_MAX_BYTES);
    test_h264_many_slices(1024u, 200000u);
    test_mpeg2_interlaced_rows();
    test_mpeg4_end_picture_e2e();
    test_mpeg4_gmc();
    test_smallest_width();
    test_vc1_end_picture_e2e();
    test_vc1_condover();
    test_vc1_intensity_comp();
    test_vc1_field_b_ic((25u << 6) | 20u, 0u, false);
    /* Both fields with a legal zero second pair (LUMSCALE2 = LUMSHIFT2 = 0: an inverting map),
     * and the bottom field alone as FFmpeg passes it (the second pair; the first at 32, 0). */
    test_vc1_field_b_ic(0u, 0u, false);
    test_vc1_field_b_ic((25u << 6) | 20u, 2u, false);
    test_vc1_field_b_ic((25u << 6) | 20u, 2u, true);
    test_vc1_field_b_ic(0u, 2u, true);
    test_vc1_field_b_ic(32u, 2u, true);
    test_mpeg2_packing();
    test_mpeg4_packing();
    test_h264_packing();
    test_h264_b_packing();
    test_vc1_packing();
    test_vc1_reference_packing();
    test_zero_alloc_ring_staging();
    test_multithread_va_safety();
    test_copyback_threads();
    test_drm_transport();
    test_surface_entry_guards();
    test_staged_reads();
    test_without_2d_core();
    test_va_writers_retained();
    test_va_writers_reset_wait();
    test_va_buffer_handle();
    test_nv12_chroma_endpoints();
    test_x11_put_surface();
    test_x11_put_surface_field_bob();
    test_x11_put_surface_field_bob_edges();
    test_vpp_bob();
    test_xv_wire();
    test_x11_overlay_route();
    test_x11_overlay_release();
    test_x11_overlay_lifetime();
    test_x11_overlay_windows();
    test_x11_overlay_takeover();
    printf("PASS poulsback_va: %u checks (lifecycle, PRIME_2, DRM ioctl, ring, MT, MPEG-2/4, "
           "H.264 & VC-1, X11 put, VPP bob, overlay)\n",
           (unsigned)checks);
    return 0;
}

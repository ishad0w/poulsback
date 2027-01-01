// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* 32x32 square twiddled mipmap-tail coalescing (docs/internals/mesa/resources.md#gpu-mipmap-generation):
 * - A lava-pattern frame (two 512x512 warp textures copied from a 1280x800 back buffer,
 *   mipmapped through generate_mipmap and sampled in a subsequent draw) must submit at most
 *   12 utility jobs (2 cover copies + 8 raster-only L1..L4 + 2 TA+3D 32x32 tail jobs),
 *   with 0 new engine BOs on the second frame.
 * - Every square POT size 32..512 (BGRA8 and BGRX8) coalesces L_16..L_1 into one 32x32
 *   twiddled job at off(L_16) (4096-aligned, span 4096, 5 draws).
 * - USSE simulation of the 5 linked tail draws against a non-uniform 32x32 source verifies
 *   exact Morton placement for all 341 texels, 0-LSB accuracy on L_16, <=1-LSB vs double box
 *   average on L_8..L_1, and alpha==255 exact on BGRX8.
 * - Edge cases: partial range (last < layout.levels - 1), base >= tail_base (16x16 and
 *   base=5), undersized BO without 4096 B slack, caller framebuffer already equal to L_32,
 *   and SUBMIT refusal on the tail job (atomic discard + exact CPU fallback).
 *
 * No GPU, GL or device.
 * usage: poulsback-mipmap-tail */
#include "poulsback_bo_uapi.h"
#include "poulsback_context.h"
#include "poulsback_context_private.h"
#include "poulsback_exec_uapi.h"
#include "poulsback_fence.h"
#include "poulsback_image.h"
#include "poulsback_nir.h"
#include "poulsback_resource.h"
#include "sgx535_texture_layout.h"
#include "sgx535_texture_words.h"
#include "sgx535_use_sim.h"
#include "nir_builder.h"
#include "test_code_write_model.h"
#include "pipe/p_screen.h"
#include "util/u_blitter.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/sync_file.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <xf86drm.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

/* ---- fake GEM / syncobj / SUBMIT model on a memfd backing store ---- */
enum { ENGINE_HANDLE = 100u, RES_HANDLE = 1000u, MAX_RECORDS = 64u, MAX_DRAWS = 16u };

struct job_record {
    uint32_t width, height;
    uint32_t flags;
    uint32_t target_handle;
    uint64_t target_va, target_size;
    bool target_twiddled;
    uint32_t draws;
    uint64_t loop_job; /* the context's capped-loop cost at frame end */
    bool bo_written;
};

struct captured_draw {
    uint32_t words[SGX535_FS_MAX_WORDS];
    uint32_t instruction_count;
    uint32_t constants[64];
    uint32_t constant_count;
    uint32_t texture_mask;
    struct sgx_texture_words texture_words;
    struct sgx535_rect cover;
};

static int mem_fd = -1;
static uint64_t mem_end;
static uint64_t class_va[6];
static unsigned engine_next, engine_live, res_next, res_live;
static unsigned sync_objects, sync_destroys, finishes;
static unsigned frame_submits, raster_only_submits;
static bool force_unrounded_bo;
static bool capture_draws;
static unsigned submit_refusals, submit_refuse_at;
static int submit_refuse_errno;

static struct job_record records[MAX_RECORDS];
static unsigned record_count;
static struct poulsback_frame_buffer last_target;
static uint32_t last_draws;
static uint64_t last_loop_job;
static struct poulsback_context *watched; /* the context whose loop cost each job records */
static bool last_target_valid;
static struct captured_draw drawn[MAX_DRAWS];
static unsigned drawn_count;
struct blit_record {
    unsigned dst_level, src_level;
    struct pipe_box to, from;
    bool fs;
};
static struct blit_record blits[MAX_DRAWS];
static unsigned blit_count;
static unsigned draw_calls, draw_refuse_at; /* the tail's Nth draw on (1-based) finds no room */

/* Track BO handle -> metadata for BO_INFO and assertions. */
static struct {
    uint32_t handle;
    uint32_t bo_class;
    uint64_t va;
    uint64_t size;
    uint64_t mmap_offset;
} res_bos[1024];
static unsigned res_bo_count;

static uint64_t res_bo_va(uint32_t handle)
{
    for (unsigned i = 0; i < res_bo_count; i++)
        if (res_bos[i].handle == handle)
            return res_bos[i].va;
    return 0;
}

static uint32_t res_handle_of(struct pipe_resource *r)
{
    struct poulsback_ws_image *img = NULL;
    uint32_t handle = 0;
    uint64_t va = 0;
    CHECK(!poulsback_resource_image_acquire(r, &img));
    CHECK(!poulsback_ws_image_gpu(img, &handle, &va));
    CHECK(!poulsback_ws_image_unref(img));
    return handle;
}

int __real_poulsback_frame_end(struct poulsback_frame_writer *,
                               const struct poulsback_frame_buffer *,
                               const struct poulsback_frame_buffer *, struct poulsback_frame_job *);
int __wrap_poulsback_frame_end(struct poulsback_frame_writer *w,
                               const struct poulsback_frame_buffer *target,
                               const struct poulsback_frame_buffer *depth,
                               struct poulsback_frame_job *job);
int __wrap_poulsback_frame_end(struct poulsback_frame_writer *w,
                               const struct poulsback_frame_buffer *target,
                               const struct poulsback_frame_buffer *depth,
                               struct poulsback_frame_job *job)
{
    last_target = *target;
    last_draws = poulsback_frame_draws(w);
    last_loop_job = watched ? watched->loop_job : 0;
    last_target_valid = true;
    return __real_poulsback_frame_end(w, target, depth, job);
}

int __real_poulsback_frame_draw_gpu(struct poulsback_frame_writer *,
                                    const struct poulsback_frame_shape *,
                                    const struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_frame_draw_gpu(struct poulsback_frame_writer *w,
                                    const struct poulsback_frame_shape *shape,
                                    const struct poulsback_frame_gpu_draw *draw);
int __wrap_poulsback_frame_draw_gpu(struct poulsback_frame_writer *w,
                                    const struct poulsback_frame_shape *shape,
                                    const struct poulsback_frame_gpu_draw *draw)
{
    if (capture_draws && drawn_count < MAX_DRAWS && draw && draw->fragment) {
        struct captured_draw *d = &drawn[drawn_count++];
        memset(d, 0, sizeof(*d));
        CHECK(draw->fragment->instruction_count * 2u <= SGX535_FS_MAX_WORDS);
        memcpy(d->words, draw->fragment->words, draw->fragment->instruction_count * 8u);
        d->instruction_count = draw->fragment->instruction_count;
        CHECK(draw->fragment->constant_count <= ARRAY_SIZE(d->constants));
        if (draw->fragment->constant_count)
            memcpy(d->constants, draw->fragment->constants, draw->fragment->constant_count * 4u);
        d->constant_count = draw->fragment->constant_count;
        d->texture_mask = draw->fragment->texture_mask;
        d->texture_words = draw->fragment->texture[0];
        if (draw->cover)
            d->cover = *draw->cover;
    }
    return __real_poulsback_frame_draw_gpu(w, shape, draw);
}

int __real_poulsback_context_operation_prepare(struct poulsback_context *,
                                               const struct poulsback_load_plan *,
                                               const struct poulsback_object_plan *,
                                               const struct poulsback_frame_prepare *, uint32_t,
                                               uint32_t);
int __wrap_poulsback_context_operation_prepare(struct poulsback_context *,
                                               const struct poulsback_load_plan *,
                                               const struct poulsback_object_plan *,
                                               const struct poulsback_frame_prepare *, uint32_t,
                                               uint32_t);
int __wrap_poulsback_context_operation_prepare(struct poulsback_context *c,
                                               const struct poulsback_load_plan *load,
                                               const struct poulsback_object_plan *objects,
                                               const struct poulsback_frame_prepare *foreground,
                                               uint32_t stream_bytes, uint32_t anonymous_bos)
{
    if (draw_refuse_at && c->mipmap_pass && c->mipmap_pass->tail_offset &&
        ++draw_calls >= draw_refuse_at)
        return POULSBACK_PREPARE_NO_FIT;
    return __real_poulsback_context_operation_prepare(c, load, objects, foreground, stream_bytes,
                                                      anonymous_bos);
}

/* The product's util_blitter rectangles while capture_draws is set. */
void __real_util_blitter_blit_generic(struct blitter_context *, struct pipe_surface *,
                                      const struct pipe_box *, struct pipe_sampler_view *,
                                      const struct pipe_box *, unsigned, unsigned, unsigned,
                                      unsigned, const struct pipe_scissor_state *, bool, bool,
                                      unsigned, void *);
void __wrap_util_blitter_blit_generic(struct blitter_context *, struct pipe_surface *,
                                      const struct pipe_box *, struct pipe_sampler_view *,
                                      const struct pipe_box *, unsigned, unsigned, unsigned,
                                      unsigned, const struct pipe_scissor_state *, bool, bool,
                                      unsigned, void *);
void __wrap_util_blitter_blit_generic(struct blitter_context *blitter, struct pipe_surface *dst,
                                      const struct pipe_box *dstbox, struct pipe_sampler_view *src,
                                      const struct pipe_box *srcbox, unsigned src_width0,
                                      unsigned src_height0, unsigned mask, unsigned filter,
                                      const struct pipe_scissor_state *scissor, bool alpha_blend,
                                      bool sample0_only, unsigned dst_sample, void *fs_override)
{
    if (capture_draws && blit_count < MAX_DRAWS)
        blits[blit_count++] = (struct blit_record){.dst_level = dst->level,
                                                   .src_level = src->u.tex.first_level,
                                                   .to = *dstbox,
                                                   .from = *srcbox,
                                                   .fs = fs_override != NULL};
    __real_util_blitter_blit_generic(blitter, dst, dstbox, src, srcbox, src_width0, src_height0,
                                     mask, filter, scissor, alpha_blend, sample0_only, dst_sample,
                                     fs_override);
}

static char driver_name[] = "poulsback";
static drmVersion driver_version = {.name = driver_name, .name_len = sizeof(driver_name) - 1};

drmVersionPtr drmGetVersion(int fd)
{
    CHECK(fd >= 0);
    return &driver_version;
}
void drmFreeVersion(drmVersionPtr version)
{
    CHECK(version == &driver_version);
}
int drmGetNodeTypeFromFd(int fd)
{
    CHECK(fd >= 0);
    return -1;
}

static uint64_t alloc_va(uint32_t bo_class, uint64_t size)
{
    CHECK(bo_class < 6u);
    const uint64_t alignment = bo_class == POULSBACK_BO_CLASS_CODE ? size : 4096u;
    uint64_t va = (class_va[bo_class] + alignment - 1u) & ~(alignment - 1u);
    if (bo_class == POULSBACK_BO_CLASS_CODE && va / 0x80000u != (va + size - 1u) / 0x80000u)
        va = (va + 0x7ffffu) & ~UINT64_C(0x7ffff);
    class_va[bo_class] = va + size;
    return va;
}

int drmIoctl(int fd, unsigned long request, void *arg)
{
    CHECK(fd >= 0);
    switch (request) {
    case DRM_IOCTL_PB_GPU_INFO: {
        struct poulsback_gpu_info *gpu = arg;
        gpu->core_id = POULSBACK_GPU_CORE_SGX535;
        gpu->caps = POULSBACK_GPU_CAP_ENGINE | POULSBACK_GPU_CAP_2D;
        return 0;
    }
    case DRM_IOCTL_PB_DISPLAY_INFO:
        return 0;
    case DRM_IOCTL_PB_CONTEXT_CREATE: {
        struct poulsback_context_create *c = arg;
        CHECK(c->abi == POULSBACK_EXEC_ABI);
        c->handle = 200u;
        return 0;
    }
    case DRM_IOCTL_PB_CONTEXT_DESTROY:
        return 0;
    case DRM_IOCTL_PB_BO_CREATE: {
        struct poulsback_bo_create *bo = arg;
        CHECK(bo->abi == POULSBACK_BO_ABI && bo->size);
        const bool is_res = bo->bo_class == POULSBACK_BO_CLASS_2D;
        const uint64_t size = (bo->size + 4095u) & ~UINT64_C(4095);
        bo->size = size;
        bo->gpu_va = alloc_va(bo->bo_class, size);
        bo->mmap_offset = mem_end;
        mem_end += size;
        if (is_res) {
            bo->handle = RES_HANDLE + res_next++;
            res_live++;
        } else {
            bo->handle = ENGINE_HANDLE + engine_next++;
            engine_live++;
        }
        CHECK(res_bo_count < ARRAY_SIZE(res_bos));
        res_bos[res_bo_count].handle = bo->handle;
        res_bos[res_bo_count].bo_class = bo->bo_class;
        res_bos[res_bo_count].va = bo->gpu_va;
        /* Simulate a BO without 4 KiB trailing slack past L_16 (fits L_1, < off(L_16)+4096). */
        res_bos[res_bo_count].size =
            (is_res && force_unrounded_bo && size > 2048u) ? size - 2048u : size;
        res_bos[res_bo_count].mmap_offset = bo->mmap_offset;
        res_bo_count++;
        return 0;
    }
    case DRM_IOCTL_PB_BO_INFO: {
        struct poulsback_bo_info *info = arg;
        CHECK(info->abi == POULSBACK_BO_ABI);
        for (unsigned i = 0; i < res_bo_count; i++) {
            if (res_bos[i].handle == info->handle) {
                info->bo_class = res_bos[i].bo_class;
                info->gpu_va = res_bos[i].va;
                info->size = res_bos[i].size;
                info->mmap_offset = res_bos[i].mmap_offset;
                info->features = POULSBACK_BO_FEATURE_CODE_WRITE;
                return 0;
            }
        }
        errno = ENOENT;
        return -1;
    }
    case DRM_IOCTL_PB_BO_CODE_WRITE: {
        struct poulsback_bo_code_write *w = arg;
        for (unsigned i = 0; i < res_bo_count; i++)
            if (res_bos[i].handle == w->handle && res_bos[i].bo_class == POULSBACK_BO_CLASS_CODE)
                return code_write_model(&poulsback_code_sgx535, w, NULL, res_bos[i].size);
        errno = ENOENT;
        return -1;
    }
    case DRM_IOCTL_GEM_CLOSE: {
        const struct drm_gem_close *c = arg;
        for (unsigned i = 0; i < res_bo_count; i++) {
            if (res_bos[i].handle == c->handle) {
                res_bos[i] = res_bos[--res_bo_count];
                break;
            }
        }
        if (c->handle >= RES_HANDLE) {
            CHECK(res_live);
            res_live--;
        } else {
            CHECK(engine_live);
            engine_live--;
        }
        return 0;
    }
    case DRM_IOCTL_PRIME_HANDLE_TO_FD: {
        struct drm_prime_handle *p = arg;
        p->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        return p->fd < 0 ? -1 : 0;
    }
    case DMA_BUF_IOCTL_EXPORT_SYNC_FILE: {
        struct dma_buf_export_sync_file *f = arg;
        f->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        return f->fd < 0 ? -1 : 0;
    }
    case DRM_IOCTL_PB_CONTEXT_FENCE:
        return 0;
    case DRM_IOCTL_SYNCOBJ_CREATE: {
        struct drm_syncobj_create *s = arg;
        s->handle = ++sync_objects;
        return 0;
    }
    case DRM_IOCTL_SYNCOBJ_DESTROY:
        sync_destroys++;
        return 0;
    case DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD: {
        struct drm_syncobj_handle *s = arg;
        s->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        return s->fd < 0 ? -1 : 0;
    }
    case DRM_IOCTL_SYNCOBJ_WAIT:
        return 0;
    case DRM_IOCTL_PB_SUBMIT: {
        const struct poulsback_submit *job = arg;
        CHECK(job->abi == POULSBACK_EXEC_ABI && job->context == 200u && job->bo_count &&
              job->out_syncobj);
        if (submit_refusals && frame_submits == submit_refuse_at) {
            submit_refusals--;
            errno = submit_refuse_errno;
            return -1;
        }
        if (job->flags & POULSBACK_SUBMIT_RASTER_ONLY) {
            CHECK(!job->ta_reg_count && !job->query_mask && !job->continuation);
            raster_only_submits++;
        }
        if (record_count < MAX_RECORDS) {
            struct job_record *rec = &records[record_count++];
            memset(rec, 0, sizeof(*rec));
            rec->width = job->width;
            rec->height = job->height;
            rec->flags = job->flags;
            if (last_target_valid) {
                rec->target_handle = last_target.handle;
                rec->target_va = last_target.gpu_va;
                rec->target_size = last_target.size;
                rec->target_twiddled = last_target.twiddled;
                rec->draws = last_draws;
                rec->loop_job = last_loop_job;
            }
            const struct poulsback_submit_bo *bos = (const void *)(uintptr_t)job->bos;
            unsigned matches = 0;
            for (unsigned i = 0; i < job->bo_count; i++) {
                if (bos[i].handle == rec->target_handle) {
                    matches++;
                    rec->bo_written = (bos[i].flags & POULSBACK_SUBMIT_BO_WRITE) != 0;
                }
            }
            CHECK(matches == 1u);
        }
        last_target_valid = false;
        frame_submits++;
        return 0;
    }
    case DMA_BUF_IOCTL_SYNC: /* libdrm's drmIoctl repeats it; this ioctl never fails */
        return ioctl(fd, request, arg);
    default:
        fprintf(stderr, "unexpected drmIoctl 0x%lx\n", request);
        exit(1);
    }
}

/* Intercept SYNC_IOC_FILE_INFO so sync-file fences report signalled status 1. */
int ioctl(int fd, unsigned long request, ...)
{
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (request == SYNC_IOC_FILE_INFO) {
        struct sync_file_info *info = arg;
        info->status = 1;
        info->num_fences = 1;
        return 0;
    }
    if (request == DMA_BUF_IOCTL_SYNC)
        return 0;
    if (request == DMA_BUF_IOCTL_EXPORT_SYNC_FILE) {
        struct dma_buf_export_sync_file *f = arg;
        f->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        return f->fd < 0 ? -1 : 0;
    }
    return drmIoctl(fd, request, arg);
}

void *mmap(void *address, size_t length, int protection, int flags, int fd, off_t offset)
{
    if (fd >= 0 && mem_fd >= 0)
        fd = mem_fd;
#ifdef SYS_mmap2
    return (void *)syscall(SYS_mmap2, address, length, protection, flags, fd, offset >> 12);
#else
    return (void *)syscall(SYS_mmap, address, length, protection, flags, fd, offset);
#endif
}

static void fence_reference(struct pipe_screen *screen, struct pipe_fence_handle **ptr,
                            struct pipe_fence_handle *fence)
{
    (void)screen;
    poulsback_fence_reference(ptr, fence);
}
static bool fence_finish(struct pipe_screen *screen, struct pipe_context *p,
                         struct pipe_fence_handle *fence, uint64_t timeout)
{
    (void)screen;
    (void)p;
    (void)fence;
    (void)timeout;
    finishes++;
    return true;
}
static bool format_supported(struct pipe_screen *screen, enum pipe_format format,
                             enum pipe_texture_target target, unsigned sample_count,
                             unsigned storage_sample_count, unsigned bind)
{
    (void)screen;
    (void)bind;
    return target == PIPE_TEXTURE_2D && sample_count <= 1 && storage_sample_count <= 1 &&
           (format == PIPE_FORMAT_B8G8R8A8_UNORM || format == PIPE_FORMAT_B8G8R8X8_UNORM);
}

static struct pipe_resource *make_tex(struct pipe_screen *screen, enum pipe_format format,
                                      unsigned width, unsigned height, unsigned last_level,
                                      unsigned bind)
{
    const struct pipe_resource t = {.target = PIPE_TEXTURE_2D,
                                    .format = format,
                                    .width0 = width,
                                    .height0 = (uint16_t)height,
                                    .depth0 = 1,
                                    .array_size = 1,
                                    .last_level = (uint8_t)last_level,
                                    .bind = bind};
    struct pipe_resource *r = screen->resource_create(screen, &t);
    CHECK(r);
    return r;
}

static void write_level(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                        unsigned width, unsigned height, const uint32_t *pixels)
{
    struct pipe_transfer *t = NULL;
    const struct pipe_box box = {.width = (int)width, .height = (int)height, .depth = 1};
    uint8_t *map = p->texture_map(p, r, level, PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE, &box, &t);
    CHECK(map && t);
    for (unsigned y = 0; y < height; y++)
        memcpy(map + (size_t)y * t->stride, pixels + (size_t)y * width, (size_t)width * 4u);
    p->texture_unmap(p, t);
}

static void read_level(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                       unsigned width, unsigned height, uint32_t *out)
{
    struct pipe_transfer *t = NULL;
    const struct pipe_box box = {.width = (int)width, .height = (int)height, .depth = 1};
    const uint8_t *map = p->texture_map(p, r, level, PIPE_MAP_READ, &box, &t);
    CHECK(map && t);
    for (unsigned y = 0; y < height; y++)
        memcpy(out + (size_t)y * width, map + (size_t)y * t->stride, (size_t)width * 4u);
    p->texture_unmap(p, t);
}

/* ---- USSE bilinear sampler model for simulating the 5 tail draws ---- */
struct sim_tex32 {
    uint32_t pixels[32 * 32]; /* B8G8R8A8 */
    bool x8;
};

static uint32_t bilinear_sample_32(void *data, unsigned sampler, unsigned plane,
                                   const float coord[3], unsigned dim)
{
    const struct sim_tex32 *tex = data;
    CHECK(sampler == 0u && plane == 0u && dim == 2u);
    float u = coord[0], v = coord[1];
    if (u < 0.0f)
        u = 0.0f;
    if (u > 1.0f)
        u = 1.0f;
    if (v < 0.0f)
        v = 0.0f;
    if (v > 1.0f)
        v = 1.0f;
    const float fx = u * 32.0f - 0.5f, fy = v * 32.0f - 0.5f;
    int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
    /* the unit keeps the sub-texel fraction to 1/64 texel, truncated
     * (docs/internals/mesa/resources.md#the-error) */
    const float ax = floorf((fx - (float)x0) * 64.0f) / 64.0f;
    const float ay = floorf((fy - (float)y0) * 64.0f) / 64.0f;
    int x1 = x0 + 1, y1 = y0 + 1;
    if (x0 < 0)
        x0 = 0;
    if (x0 > 31)
        x0 = 31;
    if (x1 < 0)
        x1 = 0;
    if (x1 > 31)
        x1 = 31;
    if (y0 < 0)
        y0 = 0;
    if (y0 > 31)
        y0 = 31;
    if (y1 < 0)
        y1 = 0;
    if (y1 > 31)
        y1 = 31;
    const uint32_t p00 = tex->pixels[y0 * 32 + x0];
    const uint32_t p10 = tex->pixels[y0 * 32 + x1];
    const uint32_t p01 = tex->pixels[y1 * 32 + x0];
    const uint32_t p11 = tex->pixels[y1 * 32 + x1];
    uint32_t out = 0;
    for (unsigned ch = 0; ch < 4u; ch++) {
        if (ch == 3u && tex->x8) {
            out |= UINT32_C(0xff) << 24;
            continue;
        }
        const float c00 = (float)((p00 >> (ch * 8u)) & 0xffu);
        const float c10 = (float)((p10 >> (ch * 8u)) & 0xffu);
        const float c01 = (float)((p01 >> (ch * 8u)) & 0xffu);
        const float c11 = (float)((p11 >> (ch * 8u)) & 0xffu);
        const float top = c00 + (c10 - c00) * ax;
        const float bot = c01 + (c11 - c01) * ax;
        const float val = top + (bot - top) * ay;
        int iv = (int)lrintf(val);
        if (iv < 0)
            iv = 0;
        if (iv > 255)
            iv = 255;
        out |= (uint32_t)iv << (ch * 8u);
    }
    return out;
}

static uint32_t sim_draw_pixel(const struct captured_draw *d, const struct sim_tex32 *tex,
                               const struct sgx_texture_words *expected, float u, float v)
{
    struct sgx535_sim sim;
    memset(&sim, 0, sizeof(sim));
    sim.sample = bilinear_sample_32;
    sim.sample_data = (void *)tex;
    sim.max_steps = 40000u;
    for (unsigned i = 0; i < d->constant_count; i++)
        sim.sa[i] = d->constants[i];
    if (d->texture_mask & 1u) {
        CHECK(!memcmp(&d->texture_words, expected, sizeof(*expected)));
    } else {
        bool patched = false;
        for (unsigned i = 0; i + 2u < d->constant_count; i++) {
            if (!memcmp(&d->constants[i], expected->word, 12u)) {
                for (unsigned k = 0; k < 3u; k++)
                    sim.sa[i + k] = 0x7e000000u | k;
                patched = true;
                break;
            }
        }
        CHECK(patched);
    }
    const float coord[3] = {u, v, 0.0f};
    const uint32_t pre = bilinear_sample_32((void *)tex, 0, 0, coord, 2);
    for (unsigned lane = 0; lane < 4u; lane++) {
        if (d->texture_mask & 1u) {
            sim.pixel[lane].pa[0] = pre;
        } else {
            sim.pixel[lane].pa[0] = sgx535_sim_bits(u);
            sim.pixel[lane].pa[1] = sgx535_sim_bits(v);
        }
    }
    if (!sgx535_sim_run(&sim, d->words, d->instruction_count)) {
        fprintf(stderr, "sgx535_sim_run failed: %s (steps %u)\n", sim.error, sim.steps);
        exit(1);
    }
    return sim.pixel[0].o[0];
}

static uint32_t morton32(unsigned x, unsigned y)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < 5u; i++) {
        v |= ((y >> i) & 1u) << (2u * i);
        v |= ((x >> i) & 1u) << (2u * i + 1u);
    }
    return v;
}

/* An interpolated texture coordinate a hair off the pixel centre (the iterator's rounding);
 * the box shaders' taps must still land on the intended 1/64 fraction. */
static float sim_uv_error;

static void verify_tail_simulation_once(const struct captured_draw draws[5],
                                        const struct pipe_box to[5],
                                        const struct sgx535_texture_layout *layout, uint64_t bo_va,
                                        unsigned tail_base, bool x8)
{
    static const unsigned sizes[5] = {16u, 8u, 4u, 2u, 1u};
    const struct sgx535_texture_sampler sampler = {
        .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE},
        .min_filter = SGX535_FILTER_LINEAR,
        .mag_filter = SGX535_FILTER_LINEAR,
        .mip_filter = SGX535_MIP_NONE};
    const struct sgx535_texture_view view = {tail_base - 1u, tail_base - 1u, 0};
    struct sgx_texture_words expected;
    CHECK(sgx535_texture_words(layout, &sampler, &view, (uint32_t)bo_va, &expected) ==
          SGX535_TEXTURE_OK);
    struct sim_tex32 src = {.x8 = x8};
    for (unsigned y = 0; y < 32u; y++)
        for (unsigned x = 0; x < 32u; x++) {
            const uint32_t b = (x * 13u + y * 7u + 19u) & 0xffu;
            const uint32_t g = ((x * 5u) ^ (y * 11u)) & 0xffu;
            const uint32_t r = ((x * y + x * 3u + y) * 7u) & 0xffu;
            const uint32_t a = x8 ? 0xffu : ((x * 9u + y * 15u + 3u) & 0xffu);
            src.pixels[y * 32u + x] = b | (g << 8) | (r << 16) | (a << 24);
        }

    /* Render all 5 draws into a simulated 32x32 twiddled 4096-byte page. */
    uint8_t page[4096];
    memset(page, 0xa5, sizeof(page));
    for (unsigned i = 0; i < 5u; i++) {
        /* where the product drew level tail_base + i (its blit box); the readback below takes
         * the level's place from the layout */
        const unsigned w = (unsigned)to[i].width, x0 = (unsigned)to[i].x, y0 = (unsigned)to[i].y;
        CHECK(to[i].width == to[i].height && draws[i].instruction_count > 0u);
        for (unsigned py = 0; py < w; py++) {
            for (unsigned px = 0; px < w; px++) {
                const float e = i ? sim_uv_error : 0.0f;
                const float u = ((float)px + 0.5f) / (float)w + e;
                const float v = ((float)py + 0.5f) / (float)w + e;
                const uint32_t pixel = sim_draw_pixel(&draws[i], &src, &expected, u, v);
                const uint32_t off = morton32(x0 + px, y0 + py) * 4u;
                memcpy(page + off, &pixel, 4u);
            }
        }
    }

    /* Read back every level via sgx535_texture_layout and compare against double box oracle. */
    const uint32_t base_off = layout->level_offset[tail_base];
    for (unsigned i = 0; i < 5u; i++) {
        const unsigned w = sizes[i];
        const unsigned block = 32u / w;
        const uint32_t lvl_off = layout->level_offset[tail_base + i] - base_off;
        for (unsigned py = 0; py < w; py++) {
            for (unsigned px = 0; px < w; px++) {
                /* Exact Morton offset of (px, py) in level (tail_base + i). */
                uint32_t m = 0;
                const unsigned bits = (unsigned)__builtin_ctz(w);
                for (unsigned b = 0; b < bits; b++) {
                    m |= ((py >> b) & 1u) << (2u * b);
                    m |= ((px >> b) & 1u) << (2u * b + 1u);
                }
                uint32_t got = 0;
                memcpy(&got, page + lvl_off + m * 4u, 4u);
                double sum[4] = {0, 0, 0, 0};
                for (unsigned dy = 0; dy < block; dy++)
                    for (unsigned dx = 0; dx < block; dx++) {
                        const uint32_t s = src.pixels[(py * block + dy) * 32u + (px * block + dx)];
                        for (unsigned ch = 0; ch < 4u; ch++)
                            sum[ch] += (double)((s >> (ch * 8u)) & 0xffu);
                    }
                for (unsigned ch = 0; ch < 4u; ch++) {
                    const int expected = (int)llround(sum[ch] / (double)(block * block));
                    const int actual = (int)((got >> (ch * 8u)) & 0xffu);
                    if (ch == 3u && x8) {
                        CHECK(actual == 255);
                    } else {
                        const int tol = i == 0u ? 0 : 1;
                        CHECK(abs(actual - expected) <= tol);
                    }
                }
            }
        }
    }
}

/* The tail's box shaders over exact, slightly low and slightly high interpolated coordinates
 * (2^-20 in uv: 1/32768 texel of L_32). L_16 is util_blitter's own one-tap copy, as on the
 * per-level route, and keeps exact coordinates. */
static void verify_tail_simulation(const struct captured_draw draws[5], const struct pipe_box to[5],
                                   const struct sgx535_texture_layout *layout, uint64_t bo_va,
                                   unsigned tail_base, bool x8)
{
    static const float errors[3] = {0.0f, -0x1p-20f, 0x1p-20f};
    for (unsigned i = 0; i < 3u; i++) {
        sim_uv_error = errors[i];
        verify_tail_simulation_once(draws, to, layout, bo_va, tail_base, x8);
    }
    sim_uv_error = 0.0f;
}

/* ---- Test 1: lava-pattern multi-copy + mipmap + sample frame ---- */
static void lava_frame_jobs(struct pipe_screen *screen, struct pipe_context *p)
{
    const unsigned binds = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
    struct pipe_resource *back = make_tex(screen, PIPE_FORMAT_B8G8R8A8_UNORM, 1280, 800, 0,
                                          binds | PIPE_BIND_DISPLAY_TARGET);
    struct pipe_resource *warp[2] = {
        make_tex(screen, PIPE_FORMAT_B8G8R8X8_UNORM, 512, 512, 9, binds),
        make_tex(screen, PIPE_FORMAT_B8G8R8X8_UNORM, 512, 512, 9, binds),
    };
    struct sgx535_texture_layout layout[2];
    for (unsigned k = 0; k < 2u; k++)
        CHECK(!poulsback_resource_texture(warp[k], &layout[k]) &&
              layout[k].type == SGX535_TEXTYPE_2D);

    struct pipe_framebuffer_state fb = {.width = 1280, .height = 800, .nr_cbufs = 1};
    fb.cbufs[0] = (struct pipe_surface){.texture = back, .format = back->format};
    p->set_framebuffer_state(p, &fb);

    /* Run two consecutive lava-like frames:
     * frame 0 populates utility slots & tail shaders; frame 1 checks 0 new engine BOs. */
    for (unsigned frame = 0; frame < 2u; frame++) {
        const unsigned made = engine_next, live = engine_live;
        const unsigned before_jobs = frame_submits, before_ro = raster_only_submits;
        record_count = 0;
        for (unsigned k = 0; k < 2u; k++) {
            /* Y-flipped CopyTexSubImage2D from 1280x800 back buffer to 512x512 warp L0. */
            const struct pipe_blit_info copy = {
                .dst = {.resource = warp[k],
                        .level = 0,
                        .format = warp[k]->format,
                        .box = {.x = 0, .y = 0, .z = 0, .width = 512, .height = 512, .depth = 1}},
                .src =
                    {.resource = back,
                     .level = 0,
                     .format = back->format,
                     .box = {.x = 0, .y = 800, .z = 0, .width = 512, .height = -512, .depth = 1}},
                .mask = PIPE_MASK_RGBA,
                .filter = PIPE_TEX_FILTER_NEAREST};
            p->blit(p, &copy);
            CHECK(!ctx(p)->error);
            if (frame == 0u && k == 0u) {
                drawn_count = blit_count = 0;
                capture_draws = true;
            }
            CHECK(p->generate_mipmap(p, warp[k], warp[k]->format, 0, 9, 0, 0));
            capture_draws = false;
            CHECK(!ctx(p)->error);
        }
        /* Target: 2 cover copies + 8 raster-only (L1..L4 x2) + 2 tail jobs = 12 utility jobs. */
        const unsigned jobs = frame_submits - before_jobs;
        const unsigned ro = raster_only_submits - before_ro;
        CHECK(jobs <= 12u);
        CHECK(jobs == 12u && ro == 10u && record_count == 12u);

        /* Verify both textures' job shapes: [0]=copy512, [1..4]=L1..L4 ro, [5]=32x32 tail. */
        for (unsigned k = 0; k < 2u; k++) {
            const unsigned base = k * 6u;
            const uint32_t handle = res_handle_of(warp[k]);
            const uint64_t bo_va = res_bo_va(handle);
            CHECK(records[base + 0].width == 512u && records[base + 0].height == 512u &&
                  (records[base + 0].flags & POULSBACK_SUBMIT_RASTER_ONLY));
            for (unsigned l = 1u; l <= 4u; l++) {
                const unsigned dim = 512u >> l;
                CHECK(records[base + l].width == dim && records[base + l].height == dim &&
                      (records[base + l].flags & POULSBACK_SUBMIT_RASTER_ONLY) &&
                      records[base + l].target_va == bo_va + layout[k].level_offset[l]);
            }
            const struct job_record *tail = &records[base + 5];
            CHECK(tail->width == 32u && tail->height == 32u &&
                  !(tail->flags & POULSBACK_SUBMIT_RASTER_ONLY) && tail->draws == 5u &&
                  tail->target_twiddled && tail->target_handle == handle && tail->bo_written &&
                  tail->target_va == bo_va + layout[k].level_offset[5] &&
                  !(layout[k].level_offset[5] & 4095u) && tail->target_size == 4096u);
            /* the tail's five draws share one job: their capped loops stay within one job's
             * budget (mipmap passes skip the per-job loop split) */
            CHECK(tail->loop_job <= SGX535_LOOP_JOB);
        }
        if (frame == 0u) {
            /* 4 single-level draws (L1..L4) + 5 tail draws = 9 draws captured. */
            CHECK(drawn_count == 9u);
            /* the product's own rectangles: five blits into level 4's 32x32 target, at
             * y = 0, 16, 24, 28, 30, each reading all of level 4; the simulation below
             * places the pixels by these boxes */
            CHECK(blit_count >= 5u);
            const struct blit_record *tail_blits = &blits[blit_count - 5u];
            static const int tail_y[5] = {0, 16, 24, 28, 30}, tail_w[5] = {16, 8, 4, 2, 1};
            struct pipe_box to[5];
            for (unsigned i = 0; i < 5u; i++) {
                const struct blit_record *b = &tail_blits[i];
                to[i] = b->to;
                CHECK(b->dst_level == 4u && b->src_level == 4u && b->fs == (i > 0u) &&
                      b->to.x == 0 && b->to.y == tail_y[i] && b->to.width == tail_w[i] &&
                      b->to.height == tail_w[i] && b->from.x == 0 && b->from.y == 0 &&
                      b->from.width == 32 && b->from.height == 32);
            }
            verify_tail_simulation(&drawn[4], to, &layout[0], res_bo_va(res_handle_of(warp[0])), 5u,
                                   true);
        } else {
            CHECK(engine_next == made && engine_live == live);
        }
    }

    /* World frame clears back buffer and binds both warp textures as samplers, then flushes. */
    struct pipe_sampler_view *sv[2];
    for (unsigned k = 0; k < 2u; k++) {
        struct pipe_sampler_view t;
        util_blitter_default_src_texture(ctx(p)->blitter, &t, warp[k], 0);
        t.u.tex.last_level = 9;
        sv[k] = p->create_sampler_view(p, warp[k], &t);
        CHECK(sv[k]);
    }
    p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 2, 0, sv);
    const union pipe_color_union black = {{0, 0, 0, 1}};
    p->clear(p, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, NULL, &black, 1.0, 0);
    p->flush(p, NULL, 0);
    CHECK(!ctx(p)->error);

    p->set_sampler_views(p, MESA_SHADER_FRAGMENT, 0, 0, 2, NULL);
    for (unsigned k = 0; k < 2u; k++)
        pipe_sampler_view_reference(&sv[k], NULL);
    static const struct pipe_framebuffer_state none;
    p->set_framebuffer_state(p, &none);
    pipe_resource_reference(&warp[0], NULL);
    pipe_resource_reference(&warp[1], NULL);
    pipe_resource_reference(&back, NULL);
}

/* ---- Test 2: all square POT sizes 32..512 (BGRA8 & BGRX8) + BGRA8 USSE sim ---- */
static void pot_sizes_jobs(struct pipe_screen *screen, struct pipe_context *p)
{
    static const enum pipe_format fmts[2] = {PIPE_FORMAT_B8G8R8A8_UNORM,
                                             PIPE_FORMAT_B8G8R8X8_UNORM};
    const unsigned binds = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
    for (unsigned f = 0; f < 2u; f++) {
        for (unsigned log2s = 5u; log2s <= 9u; log2s++) {
            const unsigned s = 1u << log2s;
            const unsigned tail_base = log2s - 4u;
            struct pipe_resource *r = make_tex(screen, fmts[f], s, s, log2s, binds);
            struct sgx535_texture_layout layout;
            CHECK(!poulsback_resource_texture(r, &layout));

            record_count = 0;
            const unsigned before = frame_submits, ro_before = raster_only_submits;
            if (f == 0u && s == 32u) {
                drawn_count = blit_count = 0;
                capture_draws = true;
            }
            CHECK(p->generate_mipmap(p, r, r->format, 0, log2s, 0, 0));
            capture_draws = false;
            CHECK(!ctx(p)->error);

            const unsigned expected_jobs = log2s - 4u;
            const unsigned expected_ro = expected_jobs - 1u;
            CHECK(frame_submits == before + expected_jobs);
            CHECK(raster_only_submits == ro_before + expected_ro);
            CHECK(record_count == expected_jobs);
            /* the storage that the first pass's read moved the texture to */
            const uint32_t handle = res_handle_of(r);
            const uint64_t bo_va = res_bo_va(handle);
            const struct job_record *tail = &records[expected_jobs - 1u];
            CHECK(tail->width == 32u && tail->height == 32u &&
                  !(tail->flags & POULSBACK_SUBMIT_RASTER_ONLY) && tail->draws == 5u &&
                  tail->target_twiddled && tail->target_handle == handle &&
                  tail->target_va == bo_va + layout.level_offset[tail_base] &&
                  tail->target_size == 4096u);
            if (f == 0u && s == 32u) {
                CHECK(drawn_count == 5u && blit_count == 5u);
                struct pipe_box to[5];
                for (unsigned i = 0; i < 5u; i++)
                    to[i] = blits[i].to;
                verify_tail_simulation(drawn, to, &layout, bo_va, tail_base, false);
            }
            pipe_resource_reference(&r, NULL);
        }
    }
}

/* ---- Test 3: edge cases, gates, and failure atomicity ---- */
static void edge_cases(struct pipe_screen *screen, struct pipe_context *p)
{
    const unsigned binds = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;

    /* (a) Partial range (last < layout.levels - 1) declines tail to preserve trailing levels. */
    {
        struct pipe_resource *r = make_tex(screen, PIPE_FORMAT_B8G8R8A8_UNORM, 512, 512, 9, binds);
        const unsigned before = frame_submits, ro = raster_only_submits;
        CHECK(p->generate_mipmap(p, r, r->format, 0, 6, 0, 0));
        CHECK(frame_submits == before + 6u && raster_only_submits == ro + 6u);
        /* (b) base == tail_base (5..9) declines tail to preserve base (16x16). */
        const unsigned before2 = frame_submits, ro2 = raster_only_submits;
        CHECK(p->generate_mipmap(p, r, r->format, 5, 9, 0, 0));
        CHECK(frame_submits == before2 + 4u && raster_only_submits == ro2 + 4u);
        pipe_resource_reference(&r, NULL);
    }

    /* (c) 16x16 (S < 32) declines tail: 4 per-level jobs. */
    {
        struct pipe_resource *r = make_tex(screen, PIPE_FORMAT_B8G8R8A8_UNORM, 16, 16, 4, binds);
        const unsigned before = frame_submits, ro = raster_only_submits;
        CHECK(p->generate_mipmap(p, r, r->format, 0, 4, 0, 0));
        CHECK(frame_submits == before + 4u && raster_only_submits == ro + 4u);
        pipe_resource_reference(&r, NULL);
    }

    /* (d) Undersized BO lacking 4096 B page slack declines tail: 9 per-level jobs. */
    {
        force_unrounded_bo = true;
        struct pipe_resource *r = make_tex(screen, PIPE_FORMAT_B8G8R8A8_UNORM, 512, 512, 9, binds);
        force_unrounded_bo = false;
        const unsigned before = frame_submits, ro = raster_only_submits;
        CHECK(p->generate_mipmap(p, r, r->format, 0, 9, 0, 0));
        CHECK(frame_submits == before + 9u && raster_only_submits == ro + 9u);
        pipe_resource_reference(&r, NULL);
    }

    /* (e) Caller already has L_32 (level 4) bound as framebuffer: tail still flushes and restores. */
    {
        struct pipe_resource *r = make_tex(screen, PIPE_FORMAT_B8G8R8A8_UNORM, 512, 512, 9, binds);
        struct pipe_framebuffer_state fb = {.width = 32, .height = 32, .nr_cbufs = 1};
        fb.cbufs[0] = (struct pipe_surface){.texture = r, .format = r->format, .level = 4};
        p->set_framebuffer_state(p, &fb);
        const unsigned before = frame_submits, ro = raster_only_submits;
        CHECK(p->generate_mipmap(p, r, r->format, 0, 9, 0, 0));
        CHECK(frame_submits == before + 5u && raster_only_submits == ro + 4u);
        CHECK(!ctx(p)->frame && ctx(p)->fb.nr_cbufs == 1u && ctx(p)->fb.cbufs[0].texture == r &&
              ctx(p)->fb.cbufs[0].level == 4u);
        static const struct pipe_framebuffer_state none;
        p->set_framebuffer_state(p, &none);
        pipe_resource_reference(&r, NULL);
    }

    /* (f) Failure atomicity: SUBMIT refusal on the tail job falls back cleanly to CPU box filter. */
    {
        static uint32_t want[6][32 * 32], got[16 * 16], junk[16 * 16];
        struct pipe_resource *r = make_tex(screen, PIPE_FORMAT_B8G8R8A8_UNORM, 32, 32, 5, binds);
        for (unsigned y = 0; y < 32u; y++)
            for (unsigned x = 0; x < 32u; x++)
                want[0][y * 32u + x] = 0xff000000u | ((x * 7u + y * 5u) & 0xffu) |
                                       (((x ^ y) * 9u) & 0xffu) << 8 | ((x * y * 3u) & 0xffu) << 16;
        for (unsigned lvl = 1u, w = 16u; lvl <= 5u; lvl++, w >>= 1)
            for (unsigned y = 0; y < w; y++)
                for (unsigned x = 0; x < w; x++) {
                    const uint32_t *s = want[lvl - 1u] + 2u * y * (2u * w) + 2u * x;
                    uint32_t v = 0;
                    for (unsigned b = 0; b < 32u; b += 8u)
                        v |= (((s[0] >> b & 0xffu) + (s[1] >> b & 0xffu) +
                               (s[2u * w] >> b & 0xffu) + (s[2u * w + 1u] >> b & 0xffu) + 2u) >>
                              2)
                             << b;
                    want[lvl][y * w + x] = v;
                }
        for (unsigned i = 0; i < ARRAY_SIZE(junk); i++)
            junk[i] = 0x5a00a55au ^ i;

        static const int errnos[2] = {ENOSPC, EINVAL};
        for (unsigned k = 0; k < 2u; k++) {
            write_level(p, r, 0, 32, 32, want[0]);
            for (unsigned lvl = 1u, w = 16u; lvl <= 5u; lvl++, w >>= 1)
                write_level(p, r, lvl, w, w, junk);
            const unsigned before = frame_submits;
            submit_refuse_at = before;
            submit_refuse_errno = errnos[k];
            submit_refusals = errnos[k] == EINVAL ? 1u : 2u;
            CHECK(p->generate_mipmap(p, r, r->format, 0, 5, 0, 0));
            CHECK(!ctx(p)->error && !submit_refusals && frame_submits == before);
            for (unsigned lvl = 1u, w = 16u; lvl <= 5u; lvl++, w >>= 1) {
                read_level(p, r, lvl, w, w, got);
                CHECK(!memcmp(got, want[lvl], (size_t)w * w * 4u));
            }
        }
        pipe_resource_reference(&r, NULL);
    }
}

/* ---- Test 4: refusals inside a 512x512 chain's tail ----
 * After L1..L4 are submitted, the tail job is refused by SUBMIT (ENOSPC past the retry, or
 * EINVAL), or its third draw is refused for capacity. Nothing more is submitted, no frame stays
 * open, the caller's framebuffer is back, and the CPU route makes every level from the base.
 * This fixture's jobs write no texels, so every level must read back as the CPU box filter. */
static void tail_refusals(struct pipe_screen *screen, struct pipe_context *p)
{
    static uint32_t want[10][512 * 512], junk[256 * 256], got[256 * 256];
    static const struct pipe_framebuffer_state none;
    const unsigned binds = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
    struct pipe_resource *r = make_tex(screen, PIPE_FORMAT_B8G8R8A8_UNORM, 512, 512, 9, binds);
    struct pipe_resource *other = make_tex(screen, PIPE_FORMAT_B8G8R8A8_UNORM, 64, 64, 0, binds);
    struct pipe_framebuffer_state fb = {.width = 64, .height = 64, .nr_cbufs = 1};
    fb.cbufs[0] = (struct pipe_surface){.texture = other, .format = other->format};
    for (unsigned y = 0; y < 512u; y++)
        for (unsigned x = 0; x < 512u; x++)
            want[0][y * 512u + x] = ((x * 7u + y * 3u) & 0xffu) | ((x ^ y) & 0xffu) << 8 |
                                    ((x * y) & 0xffu) << 16 | ((x * 5u + y * 9u) & 0xffu) << 24;
    for (unsigned lvl = 1u, w = 256u; lvl <= 9u; lvl++, w >>= 1)
        for (unsigned y = 0; y < w; y++)
            for (unsigned x = 0; x < w; x++) {
                const uint32_t *t = want[lvl - 1u] + 2u * y * (2u * w) + 2u * x;
                uint32_t v = 0;
                for (unsigned b = 0; b < 32u; b += 8u)
                    v |= (((t[0] >> b & 0xffu) + (t[1] >> b & 0xffu) + (t[2u * w] >> b & 0xffu) +
                           (t[2u * w + 1u] >> b & 0xffu) + 2u) >>
                          2)
                         << b;
                want[lvl][y * w + x] = v;
            }
    for (unsigned i = 0; i < ARRAY_SIZE(junk); i++)
        junk[i] = 0x3c00c33cu ^ i;
    for (unsigned k = 0; k < 3u; k++) {
        write_level(p, r, 0, 512, 512, want[0]);
        for (unsigned lvl = 1u, w = 256u; lvl <= 9u; lvl++, w >>= 1)
            write_level(p, r, lvl, w, w, junk);
        p->set_framebuffer_state(p, &fb);
        const unsigned before = frame_submits;
        if (k < 2u) {
            submit_refuse_at = before + 4u;
            submit_refuse_errno = k ? EINVAL : ENOSPC;
            submit_refusals = k ? 1u : 2u; /* no retry for EINVAL */
        } else {
            draw_calls = 0;
            draw_refuse_at = 3u;
        }
        CHECK(p->generate_mipmap(p, r, r->format, 0, 9, 0, 0));
        CHECK(k < 2u || draw_calls >= draw_refuse_at);
        draw_refuse_at = 0;
        CHECK(!ctx(p)->error && !submit_refusals && frame_submits == before + 4u);
        CHECK(!ctx(p)->frame && !ctx(p)->mipmap_pass && ctx(p)->fb.cbufs[0].texture == other &&
              ctx(p)->fb.width == 64u && ctx(p)->fb.height == 64u);
        for (unsigned lvl = 1u, w = 256u; lvl <= 9u; lvl++, w >>= 1) {
            read_level(p, r, lvl, w, w, got);
            CHECK(!memcmp(got, want[lvl], (size_t)w * w * 4u));
        }
        p->set_framebuffer_state(p, &none);
    }
    pipe_resource_reference(&other, NULL);
    pipe_resource_reference(&r, NULL);
}

/* ---- Test 5: a refused target through the driver's own draws ----
 * An FBO whose colour attachment has no render-target form binds nothing; its clears are skipped
 * and counted. util_blitter's restore (a flipped copy, a mipmap chain with its tail) puts that
 * framebuffer back, not the empty one that stands for it, so they still are. */
static void refused_target_kept(struct pipe_screen *screen, struct pipe_context *p)
{
    static const struct pipe_framebuffer_state none;
    const unsigned binds = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW;
    const union pipe_color_union black = {0};
    struct poulsback_context *c = ctx(p);
    struct pipe_resource *from = make_tex(screen, PIPE_FORMAT_B8G8R8A8_UNORM, 512, 512, 0, binds);
    struct pipe_resource *to = make_tex(screen, PIPE_FORMAT_B8G8R8A8_UNORM, 512, 512, 9, binds);
    struct pipe_resource *sample_only =
        make_tex(screen, PIPE_FORMAT_B8G8R8A8_UNORM, 64, 64, 0, PIPE_BIND_SAMPLER_VIEW);
    struct pipe_framebuffer_state fb = {.width = 64, .height = 64, .nr_cbufs = 1};
    fb.cbufs[0] = (struct pipe_surface){.texture = sample_only, .format = sample_only->format};
    const struct pipe_blit_info flip = {
        .dst = {.resource = to,
                .format = to->format,
                .box = {.width = 512, .height = 512, .depth = 1}},
        .src = {.resource = from,
                .format = from->format,
                .box = {.y = 512, .width = 512, .height = -512, .depth = 1}},
        .mask = PIPE_MASK_RGBA,
        .filter = PIPE_TEX_FILTER_NEAREST};
    p->set_framebuffer_state(p, &fb);
    CHECK(c->target_refused && !c->fb.nr_cbufs);
    for (unsigned k = 0; k < 2u; k++) {
        const unsigned jobs = frame_submits;
        if (k)
            CHECK(p->generate_mipmap(p, to, to->format, 0, 9, 0, 0));
        else
            p->blit(p, &flip);
        p->flush(p, NULL, 0);
        CHECK(!c->error && frame_submits > jobs);
        CHECK(c->target_refused && util_framebuffer_state_equal(&c->bound_fb, &fb));
        const uint64_t skipped = c->skipped;
        p->clear(p, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0, NULL, &black, 1.0, 0);
        CHECK(!c->error && !c->frame && c->skipped == skipped + 1u);
    }
    p->set_framebuffer_state(p, &none);
    pipe_resource_reference(&sample_only, NULL);
    pipe_resource_reference(&to, NULL);
    pipe_resource_reference(&from, NULL);
}

int main(void)
{
    mem_fd = memfd_create("poulsback-mipmap-tail", MFD_CLOEXEC);
    CHECK(mem_fd >= 0 && !ftruncate(mem_fd, 256 << 20));
    const int drm_fd = open("/dev/zero", O_RDWR | O_CLOEXEC);
    CHECK(drm_fd >= 0);
    const uint64_t starts[6] = {0x60000000u, 0x20000000u, 0x40000000u,
                                0x50000000u, 0x70000000u, 0x34000000u};
    memcpy(class_va, starts, sizeof(class_va));

    struct pipe_screen screen = {.fence_reference = fence_reference,
                                 .fence_finish = fence_finish,
                                 .is_format_supported = format_supported};
    struct poulsback_resource_domain *domain = NULL;
    CHECK(!poulsback_resource_domain_create(&screen, drm_fd, &domain));
    glsl_type_singleton_init_or_ref();
    poulsback_nir_screen_init(&screen);

    struct pipe_context *p = poulsback_context_create(&screen, NULL, 0);
    CHECK(p);
    watched = ctx(p);

    lava_frame_jobs(&screen, p);
    pot_sizes_jobs(&screen, p);
    edge_cases(&screen, p);
    tail_refusals(&screen, p);
    refused_target_kept(&screen, p);

    p->destroy(p);

    /* A context created after a GPU loss reports no reset for it, only a later one
     * (poulsback_lost.h): its creation records the losses so far. */
    CHECK(poulsback_lost_note(-EIO) == -EIO);
    p = poulsback_context_create(&screen, NULL, PIPE_CONTEXT_LOSE_CONTEXT_ON_RESET);
    CHECK(p && p->get_device_reset_status(p) == PIPE_NO_RESET);
    CHECK(poulsback_lost_note(-EIO) == -EIO);
    CHECK(p->get_device_reset_status(p) == PIPE_UNKNOWN_CONTEXT_RESET);
    CHECK(p->get_device_reset_status(p) == PIPE_NO_RESET);
    p->destroy(p);
    poulsback_resource_domain_destroy(domain);
    glsl_type_singleton_decref();
    CHECK(!engine_live && !res_live && sync_objects == sync_destroys);
    close(drm_fd);
    close(mem_fd);
    printf("poulsback-mipmap-tail: PASS (submits=%u, raster_only=%u, finishes=%u)\n", frame_submits,
           raster_only_submits, finishes);
    return 0;
}

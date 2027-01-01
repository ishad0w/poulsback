// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Deterministic read-only ioctl fixture; no DRM node or GL context is opened. */
/* The release build sets NDEBUG (b_ndebug=true); this test checks with assert() and keeps it. */
#undef NDEBUG
#include "poulsback_exec_uapi.h"
#include "poulsback_public.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_context.h"
#include "poulsback_resource.h"
#include "poulsback_texture.h"
#include "poulsback_vertex.h"
#include "sgx535_fs.h"
#include "sgx535_texture_words.h"
#include "sgx535_vertex.h"
#include "sgx535_vertex_nir.h"
#include "test_ledger_dump.h"
#include "main/formats.h"
#include "state_tracker/st_context.h"
#include "state_tracker/st_format.h"
#include "state_tracker/st_texture.h"
#include "pipe/p_screen.h"
#include "pipe/p_state.h"
#include "util/format/u_format.h"
#include <assert.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xf86drm.h>

static drmVersion fixture;
static unsigned query_count, free_count;
static int query_fails;
static unsigned domain_creates, domain_destroys;
static bool domain_fails;
static struct pipe_screen *domain_screen;

/* Keep constructor ownership checks independent of opening a DRM namespace.
 * Actual context/uniform/draw consumers have their separate Mesa fixtures. */
int poulsback_resource_domain_create(struct pipe_screen *screen, int fd,
                                     struct poulsback_resource_domain **out)
{
    assert(screen && fd == 7 && out);
    domain_creates++;
    if (domain_fails)
        return -ENOMEM;
    assert(!domain_screen);
    domain_screen = screen;
    *out = (struct poulsback_resource_domain *)&domain_screen;
    return 0;
}

int poulsback_resource_domain_error(struct poulsback_resource_domain *domain)
{
    (void)domain;
    return -EBUSY;
}

int poulsback_resource_domain_destroy(struct poulsback_resource_domain *domain)
{
    assert(domain == (struct poulsback_resource_domain *)&domain_screen && domain_screen);
    domain_screen = NULL;
    domain_destroys++;
    return 0;
}

/* The metrics sample reads the buffer counts; keep resource.o, whose domain
 * functions are stubbed above, out of the link. */
bool poulsback_resource_buffer_counts(struct pipe_screen *screen, struct poulsback_slab_stats *out)
{
    (void)screen;
    (void)out;
    return false;
}

/* The flags the published screen's context_create passes on, once main allows a call: the
 * loader's construction itself creates no context. */
static bool context_allowed;
static int context_error;
static unsigned context_flags;
struct pipe_context *poulsback_context_create(struct pipe_screen *screen, void *private,
                                              unsigned flags)
{
    (void)screen;
    (void)private;
    assert(context_allowed && "loader construction must not create a context");
    context_flags = flags;
    if (context_error) {
        errno = context_error;
        return NULL;
    }
    return (struct pipe_context *)&context_flags;
}

/* No screen here is made with driconf options, or for a program that has an entry
 * (test_swap_depth.c has them). */
void poulsback_context_swapped_depth(struct pipe_context *context, bool keep, bool drop)
{
    (void)context;
    assert(!keep && !drop);
}

/* The screen reads poulsback_vertex_element from vertex.o, whose draw paths
 * name these; the loader never draws. Defined here, resource.o and image.o
 * stay out of the link. */
bool poulsback_resource_index_range(struct pipe_resource *r, struct poulsback_index_range *range,
                                    uint32_t *writes)
{
    (void)r, (void)range, (void)writes;
    assert(!"loader construction must not scan an index range");
    return false;
}

void poulsback_resource_index_range_keep(struct pipe_resource *r,
                                         const struct poulsback_index_range *range, uint32_t writes)
{
    (void)r, (void)range, (void)writes;
    assert(!"loader construction must not keep an index range");
}

int poulsback_resource_buffer_borrow(struct pipe_resource *r, const void **out, size_t *bytes)
{
    (void)r, (void)out, (void)bytes;
    assert(!"loader construction must not read a buffer");
    return -ENODEV;
}

int poulsback_resource_buffer_get(struct pipe_resource *r, uint64_t sequence,
                                  struct poulsback_resource_gpu *out)
{
    (void)r, (void)sequence, (void)out;
    assert(!"loader construction must not map a buffer");
    return -ENODEV;
}

/* the vertex fetch's readers: the plain ones, beside no transfer */
int poulsback_resource_buffer_fetch(struct pipe_resource *r, uint64_t seq, uint64_t first,
                                    uint64_t end, struct poulsback_resource_gpu *out)
{
    (void)first, (void)end;
    return poulsback_resource_buffer_get(r, seq, out);
}
/* asked for a buffer written in parts, and none here is */
int poulsback_resource_buffer_copied(struct pipe_resource *r, const uint64_t fetch[2], void *out,
                                     size_t *bytes)
{
    (void)r, (void)fetch, (void)out, (void)bytes;
    abort();
}
const void *poulsback_resource_buffer_lock(struct pipe_resource *r)
{
    (void)r;
    abort(); /* loader construction copies no rows */
}
void poulsback_resource_buffer_unlock(struct pipe_resource *r)
{
    (void)r;
    abort();
}
int poulsback_resource_buffer_fetch_borrow(struct pipe_resource *r, uint64_t first, uint64_t end,
                                           const void **out, size_t *bytes)
{
    (void)first, (void)end;
    return poulsback_resource_buffer_borrow(r, out, bytes);
}
int poulsback_resource_buffer_read(struct pipe_resource *r, uint64_t sequence, size_t offset,
                                   size_t bytes, struct poulsback_resource_gpu *out)
{
    (void)offset, (void)bytes;
    return poulsback_resource_buffer_get(r, sequence, out);
}
/* the flat cache's write counts and kept rows: nothing is kept during construction */
bool poulsback_resource_buffer_writes(struct pipe_resource *r, uint64_t *serial, uint32_t *writes)
{
    (void)r, (void)serial, (void)writes;
    return false;
}
int poulsback_resource_buffer_initial(const struct pipe_context *p, struct pipe_resource *r,
                                      void **cpu, size_t *bytes)
{
    (void)p, (void)r, (void)cpu, (void)bytes;
    return -EINVAL;
}

int poulsback_ws_render_stream(struct poulsback_ws_render *render, uint32_t bytes,
                               uint32_t alignment, void **cpu, uint64_t *address, uint32_t *handle)
{
    (void)render, (void)bytes, (void)alignment, (void)cpu, (void)address, (void)handle;
    assert(!"loader construction must not stream");
    return -ENODEV;
}

void poulsback_ws_render_sequence(struct poulsback_ws_render *render, uint64_t *address,
                                  uint32_t *handle)
{
    (void)render, (void)address, (void)handle;
    assert(!"loader construction must not sequence a job");
}

int poulsback_ws_render_witness(struct poulsback_ws_render *render, const char *name,
                                uint32_t *address)
{
    (void)render, (void)name, (void)address;
    assert(!"loader construction must not take a truncation witness");
    return -ENODEV;
}
int poulsback_ws_render_local(struct poulsback_ws_render *render, enum poulsback_local_stage stage,
                              uint32_t stride, uint32_t bytes, uint64_t *address)
{
    (void)render, (void)stage, (void)stride, (void)bytes, (void)address;
    assert(!"loader construction must not take a scratch area");
    return -ENODEV;
}

/* GPU_INFO's answer; gpu_error: the errno of a refusal */
static struct poulsback_gpu_info gpu_fixture = {
    .core_id = POULSBACK_GPU_CORE_SGX535, .caps = POULSBACK_GPU_CAP_ENGINE | POULSBACK_GPU_CAP_2D};
static int gpu_error, gpu_queries;
static int gpu_info(void *arg)
{
    const struct poulsback_gpu_info query = {.abi = POULSBACK_GPU_INFO_ABI};
    assert(!memcmp(arg, &query, sizeof(query)));
    gpu_queries++;
    errno = gpu_error;
    if (gpu_error)
        return -1;
    memcpy(arg, &gpu_fixture, sizeof(gpu_fixture));
    return 0;
}
/* The kernel's answer to the one other request a new screen makes: its limit and the room, or a
 * refusal by a kernel without the query. */
static uint64_t budget_bytes, budget_free_bytes;
static unsigned budget_queries;
int drmIoctl(int fd, unsigned long request, void *arg)
{
    struct poulsback_bo_budget *budget = arg;
    if (request == DRM_IOCTL_PB_GPU_INFO && fd == 7)
        return gpu_info(arg);
    assert(fd == 7 && request == DRM_IOCTL_PB_BO_BUDGET && budget->abi == POULSBACK_BO_ABI);
    assert(!budget->ordinary_bytes && !budget->ordinary_free_bytes && !budget->reserved[0] &&
           !budget->reserved[1] && !budget->reserved[2]);
    budget_queries++;
    if (!budget_bytes) {
        errno = EINVAL;
        return -1;
    }
    budget->ordinary_bytes = budget_bytes;
    budget->ordinary_free_bytes = budget_free_bytes;
    return 0;
}

drmVersionPtr drmGetVersion(int fd)
{
    assert(fd == 7);
    query_count++;
    return query_fails ? NULL : &fixture;
}

/* The GMA 500 the kernel binds (docs/re/register.md) at an arbitrary address. */
static drmPciBusInfo device_pci = {.domain = 1, .bus = 2, .dev = 3, .func = 4};
static drmPciDeviceInfo device_info = {.vendor_id = 0x8086, .device_id = 0x8108};
static drmDevice device_fixture = {
    .bustype = DRM_BUS_PCI, .businfo.pci = &device_pci, .deviceinfo.pci = &device_info};
static int device_error, device_frees;
int drmGetDevice2(int fd, uint32_t flags, drmDevicePtr *out)
{
    assert(fd == 7 && !flags);
    if (device_error)
        return device_error;
    *out = &device_fixture;
    return 0;
}
void drmFreeDevice(drmDevicePtr *device)
{
    assert(*device == &device_fixture);
    *device = NULL;
    device_frees++;
}
void drmFreeVersion(drmVersionPtr version)
{
    assert(version == &fixture);
    free_count++;
}

/* No cap advertises a texture the resource layer refuses: every format,
 * target and use the screen takes for a sampled (or rendered) 2D, rectangle,
 * cube or 3D texture has an EMGD layout at 32 pixels a side (3D: 16 slices),
 * of one level and of the whole chain (a rectangle has one). A BGRA8 or BGRX8
 * texture of one 2D level (a rectangle too) is an image and the depth
 * attachments sample their planes (the resource fixtures). Refusals by size
 * remain: an NPOT DXT texture has no layout. */
static unsigned caps_layouts(struct pipe_screen *screen)
{
    static const enum pipe_texture_target targets[4] = {PIPE_TEXTURE_2D, PIPE_TEXTURE_CUBE,
                                                        PIPE_TEXTURE_3D, PIPE_TEXTURE_RECT};
    unsigned n = 0;
    for (unsigned f = 1; f < PIPE_FORMAT_COUNT; f++)
        for (unsigned k = 0; k < 8; k++) {
            struct pipe_resource t = {.format = (enum pipe_format)f, .target = targets[k / 2u]};
            struct sgx535_texture_layout l;
            t.bind = PIPE_BIND_SAMPLER_VIEW | (k % 2u ? PIPE_BIND_RENDER_TARGET : 0u);
            if (f == PIPE_FORMAT_Z16_UNORM || f == PIPE_FORMAT_Z24X8_UNORM ||
                f == PIPE_FORMAT_Z24_UNORM_S8_UINT ||
                !screen->is_format_supported(screen, t.format, t.target, 0, 0, t.bind))
                continue;
            t.width0 = t.height0 = 32, t.depth0 = t.target == PIPE_TEXTURE_3D ? 16 : 1;
            t.array_size = t.target == PIPE_TEXTURE_CUBE ? 6 : 1;
            for (t.last_level = 0; t.last_level <= (t.target == PIPE_TEXTURE_RECT ? 0 : 5);
                 t.last_level += 5)
                /* every 32 x 32 one has a layout, a mipmapped DXT cube's included */
                if (!(!t.last_level &&
                      (t.target == PIPE_TEXTURE_2D || t.target == PIPE_TEXTURE_RECT) &&
                      (f == PIPE_FORMAT_B8G8R8A8_UNORM || f == PIPE_FORMAT_B8G8R8X8_UNORM))) {
                    if (!poulsback_texture_layout(SGX_USE_SGX535, &t, &l))
                        fprintf(stderr, "caps: %s target %u bind 0x%x last %u has no layout\n",
                                util_format_name(t.format), t.target, t.bind, t.last_level);
                    assert(poulsback_texture_layout(SGX_USE_SGX535, &t, &l));
                    n++;
                }
        }
    return n;
}

/* A texture Mesa asks for always has a pipe format. st_ChooseTextureFormat
 * takes the first format of the GL internal format's row of format_map
 * (Mesa 26.2.4, mesa/state_tracker/st_format.c) that is_format_supported
 * accepts for the target, with the bindings of the texture (sampler view, and
 * a depth or colour attachment for the formats it expects to render), then
 * once more with the sampler view alone (not for a texture of the renderbuffer
 * kind, below); _mesa_choose_texture_format asserts (teximage.c:2979) when none
 * is. The rows are those of the copied formats: piglit's copyteximage and
 * dEQP's basic_copyteximage2d, DEFAULT_RGB_FORMATS and DEFAULT_RGBA_FORMATS
 * written out. A texture whose internal format equals its format with a packed
 * type (GL_RGBA with 4_4_4_4 or 8_8_8_8, GL_RGB with 5_6_5; piglit's
 * texture-packed-formats on a 3D texture) is of the renderbuffer kind: st asks
 * for a render target and makes no second attempt (st_format.c:1371-1376, 1419,
 * 1456). */
#define RGBA_FORMATS                                                                               \
    PIPE_FORMAT_R8G8B8A8_UNORM, PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_A8R8G8B8_UNORM,            \
        PIPE_FORMAT_A8B8G8R8_UNORM
#define RGB_FORMATS                                                                                \
    PIPE_FORMAT_R8G8B8X8_UNORM, PIPE_FORMAT_B8G8R8X8_UNORM, PIPE_FORMAT_R8G8B8_UNORM,              \
        PIPE_FORMAT_X8R8G8B8_UNORM, PIPE_FORMAT_B8G8R8_UNORM, PIPE_FORMAT_X8B8G8R8_UNORM,          \
        PIPE_FORMAT_B5G6R5_UNORM, RGBA_FORMATS
#define DEPTH_ROW_END PIPE_FORMAT_NONE
static const struct st_row {
    const char *gl;
    unsigned bind; /* the first attempt's bindings besides the sampler view */
    enum pipe_format formats[16];
    enum pipe_format rect; /* the pick on a rectangle: what the screen must give st */
    const char *as_1d;     /* the row of a 1D texture when this one names a compressed format */
    bool renderbuffer;     /* the renderbuffer kind: the sampler-only second attempt is not made */
} st_rows[] = {
    {"GL_RGB8", PIPE_BIND_RENDER_TARGET, {RGB_FORMATS}, PIPE_FORMAT_B8G8R8X8_UNORM},
    {"GL_RGB16",
     0,
     {PIPE_FORMAT_R16G16B16X16_UNORM, PIPE_FORMAT_R16G16B16A16_UNORM, RGB_FORMATS},
     PIPE_FORMAT_B8G8R8X8_UNORM},
    {"GL_RGB16F",
     PIPE_BIND_RENDER_TARGET,
     {PIPE_FORMAT_R16G16B16_FLOAT, PIPE_FORMAT_R16G16B16X16_FLOAT, PIPE_FORMAT_R16G16B16A16_FLOAT,
      PIPE_FORMAT_R32G32B32_FLOAT, PIPE_FORMAT_R32G32B32A32_FLOAT},
     PIPE_FORMAT_R16G16B16A16_FLOAT},
    {"GL_RGB32F",
     PIPE_BIND_RENDER_TARGET,
     {PIPE_FORMAT_R32G32B32_FLOAT, PIPE_FORMAT_R32G32B32X32_FLOAT, PIPE_FORMAT_R32G32B32A32_FLOAT},
     PIPE_FORMAT_R32G32B32A32_FLOAT},
    {"GL_RGBA8", PIPE_BIND_RENDER_TARGET, {RGBA_FORMATS}, PIPE_FORMAT_B8G8R8A8_UNORM},
    {"GL_SRGB8",
     0,
     {PIPE_FORMAT_R8G8B8X8_SRGB, PIPE_FORMAT_B8G8R8X8_SRGB, PIPE_FORMAT_R8G8B8A8_SRGB,
      PIPE_FORMAT_B8G8R8A8_SRGB, PIPE_FORMAT_A8R8G8B8_SRGB, PIPE_FORMAT_A8B8G8R8_SRGB},
     PIPE_FORMAT_B8G8R8X8_SRGB},
    {"GL_SRGB8_ALPHA8",
     0,
     {PIPE_FORMAT_R8G8B8A8_SRGB, PIPE_FORMAT_B8G8R8A8_SRGB, PIPE_FORMAT_A8R8G8B8_SRGB,
      PIPE_FORMAT_A8B8G8R8_SRGB},
     PIPE_FORMAT_B8G8R8A8_SRGB},
    {"GL_RGBA16", 0, {PIPE_FORMAT_R16G16B16A16_UNORM, RGBA_FORMATS}, PIPE_FORMAT_B8G8R8A8_UNORM},
    {"GL_RGBA16F",
     PIPE_BIND_RENDER_TARGET,
     {PIPE_FORMAT_R16G16B16A16_FLOAT, PIPE_FORMAT_R32G32B32A32_FLOAT},
     PIPE_FORMAT_R16G16B16A16_FLOAT},
    {"GL_RGBA32F",
     PIPE_BIND_RENDER_TARGET,
     {PIPE_FORMAT_R32G32B32A32_FLOAT},
     PIPE_FORMAT_R32G32B32A32_FLOAT},
    {"GL_COMPRESSED_RGB",
     0,
     {PIPE_FORMAT_DXT1_RGB, RGB_FORMATS},
     PIPE_FORMAT_B8G8R8X8_UNORM,
     "GL_RGB"},
    {"GL_COMPRESSED_RGBA",
     0,
     {PIPE_FORMAT_DXT5_RGBA, RGBA_FORMATS},
     PIPE_FORMAT_B8G8R8A8_UNORM,
     "GL_RGBA"},
    {"GL_LUMINANCE",
     0,
     {PIPE_FORMAT_L8_UNORM, PIPE_FORMAT_L8A8_UNORM, RGB_FORMATS},
     PIPE_FORMAT_B8G8R8X8_UNORM},
    {"GL_LUMINANCE_ALPHA", 0, {PIPE_FORMAT_L8A8_UNORM, RGBA_FORMATS}, PIPE_FORMAT_B8G8R8A8_UNORM},
    {"GL_INTENSITY", 0, {PIPE_FORMAT_I8_UNORM, RGBA_FORMATS}, PIPE_FORMAT_B8G8R8A8_UNORM},
    {"GL_ALPHA", 0, {PIPE_FORMAT_A8_UNORM, RGBA_FORMATS}, PIPE_FORMAT_B8G8R8A8_UNORM},
    {"GL_RGB", PIPE_BIND_RENDER_TARGET, {RGB_FORMATS}, PIPE_FORMAT_B8G8R8X8_UNORM},
    {"GL_RGBA", PIPE_BIND_RENDER_TARGET, {RGBA_FORMATS}, PIPE_FORMAT_B8G8R8A8_UNORM},
    {"GL_DEPTH_COMPONENT",
     PIPE_BIND_DEPTH_STENCIL,
     {PIPE_FORMAT_Z24X8_UNORM, PIPE_FORMAT_X8Z24_UNORM, PIPE_FORMAT_Z16_UNORM,
      PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_FORMAT_S8_UINT_Z24_UNORM},
     PIPE_FORMAT_Z24X8_UNORM},
    {"GL_DEPTH_COMPONENT16",
     PIPE_BIND_DEPTH_STENCIL,
     {PIPE_FORMAT_Z16_UNORM, PIPE_FORMAT_Z24X8_UNORM, PIPE_FORMAT_X8Z24_UNORM,
      PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_FORMAT_S8_UINT_Z24_UNORM},
     PIPE_FORMAT_Z24X8_UNORM},
    {"GL_DEPTH_COMPONENT24",
     PIPE_BIND_DEPTH_STENCIL,
     {PIPE_FORMAT_Z24X8_UNORM, PIPE_FORMAT_X8Z24_UNORM, PIPE_FORMAT_Z16_UNORM,
      PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_FORMAT_S8_UINT_Z24_UNORM},
     PIPE_FORMAT_Z24X8_UNORM},
    {"GL_DEPTH24_STENCIL8",
     PIPE_BIND_DEPTH_STENCIL,
     {PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_FORMAT_S8_UINT_Z24_UNORM},
     PIPE_FORMAT_Z24_UNORM_S8_UINT},
    {"GL_RGB5",
     PIPE_BIND_RENDER_TARGET,
     {PIPE_FORMAT_B5G5R5X1_UNORM, PIPE_FORMAT_X1B5G5R5_UNORM, PIPE_FORMAT_B5G5R5A1_UNORM,
      PIPE_FORMAT_A1B5G5R5_UNORM, RGB_FORMATS},
     PIPE_FORMAT_B8G8R8X8_UNORM},
    {"GL_RGB5_A1",
     0,
     {PIPE_FORMAT_B5G5R5A1_UNORM, PIPE_FORMAT_A1B5G5R5_UNORM, RGBA_FORMATS},
     PIPE_FORMAT_B8G8R8A8_UNORM},
    {"GL_RGBA4",
     PIPE_BIND_RENDER_TARGET,
     {PIPE_FORMAT_B4G4R4A4_UNORM, PIPE_FORMAT_A4B4G4R4_UNORM, RGBA_FORMATS},
     PIPE_FORMAT_B8G8R8A8_UNORM},
    {"GL_RGB565", 0, {PIPE_FORMAT_B5G6R5_UNORM, RGB_FORMATS}, PIPE_FORMAT_B8G8R8X8_UNORM},
    {"GL_RGB (5_6_5, renderbuffer kind)",
     PIPE_BIND_RENDER_TARGET,
     {PIPE_FORMAT_B5G6R5_UNORM, RGB_FORMATS},
     PIPE_FORMAT_B8G8R8X8_UNORM,
     NULL,
     true},
    {"GL_RGBA (packed, renderbuffer kind)",
     PIPE_BIND_RENDER_TARGET,
     {PIPE_FORMAT_B4G4R4A4_UNORM, PIPE_FORMAT_A4B4G4R4_UNORM, RGBA_FORMATS},
     PIPE_FORMAT_B8G8R8A8_UNORM,
     NULL,
     true},
};

static enum pipe_format st_pick(struct pipe_screen *screen, const struct st_row *row,
                                enum pipe_texture_target target, unsigned bind)
{
    for (unsigned i = 0; i < ARRAY_SIZE(row->formats) && row->formats[i]; i++)
        if (screen->is_format_supported(screen, row->formats[i], target, 0, 0, bind))
            return row->formats[i];
    return PIPE_FORMAT_NONE;
}

/* The pick for ROW on TARGET, as st_ChooseTextureFormat makes it. */
static enum pipe_format st_choice(struct pipe_screen *screen, const struct st_row *row,
                                  enum pipe_texture_target target)
{
    const enum pipe_format first = st_pick(screen, row, target, PIPE_BIND_SAMPLER_VIEW | row->bind);
    if (first || row->renderbuffer)
        return first;
    return st_pick(screen, row, target, PIPE_BIND_SAMPLER_VIEW);
}

/* Whether the texture layer makes the picked texture (a depth one: a depth
 * capture). */
static bool st_created(enum pipe_format format, enum pipe_texture_target target, unsigned bind)
{
    const struct pipe_resource t = {.format = format,
                                    .target = target,
                                    .bind = bind,
                                    .width0 = 16,
                                    .height0 = target == PIPE_TEXTURE_1D ? 1 : 16,
                                    .depth0 = target == PIPE_TEXTURE_3D ? 4 : 1,
                                    .array_size = target == PIPE_TEXTURE_CUBE ? 6 : 1};
    struct poulsback_depth_capture_description depth;
    struct sgx535_texture_layout layout;
    struct poulsback_ws_layout image;
    if (util_format_has_depth(util_format_description(format)))
        return poulsback_texture_depth_capture(&t, &depth);
    return poulsback_texture_layout(SGX_USE_SGX535, &t, &layout) ||
           poulsback_texture_linear_layout(&t, 0, &image);
}

/* Every row on every target Mesa asks for has a pick that the texture layer
 * makes. The gaps are depth on a cube: _mesa_choose_texture_format
 * asserts for a glCopyTexImage2D into one (copytexture_error_check has no
 * target check for depth; glTexImage2D has, until GL 3.0), and the stored
 * depth planes have no cube form. The renderbuffer kind on a 3D texture
 * (glTexImage3D with a packed type) selects a writable BGRA8 or BGRX8 fallback.
 * Mesa never asks
 * for depth in a 3D texture.
 * A rectangle must pick the row's `rect` format and a 1D texture models st's
 * uncompressed substitute for a generic compressed format. Returns the picks
 * and the gaps. */
static unsigned st_choices(struct pipe_screen *screen, unsigned *gaps, unsigned *slice_gaps)
{
    static const enum pipe_texture_target targets[] = {
        PIPE_TEXTURE_1D, PIPE_TEXTURE_2D, PIPE_TEXTURE_RECT, PIPE_TEXTURE_CUBE, PIPE_TEXTURE_3D};
    unsigned picks = 0;
    *gaps = *slice_gaps = 0;
    for (unsigned r = 0; r < ARRAY_SIZE(st_rows); r++)
        for (unsigned t = 0; t < ARRAY_SIZE(targets); t++) {
            const struct st_row *row = &st_rows[r];
            /* st_ChooseTextureFormat (st_format.c:1404-1411): no compression
             * for a 1D texture, the request is the uncompressed format */
            if (targets[t] == PIPE_TEXTURE_1D && row->as_1d) {
                const char *plain = row->as_1d;
                for (unsigned k = 0; k < ARRAY_SIZE(st_rows); k++)
                    if (!strcmp(st_rows[k].gl, plain))
                        row = &st_rows[k];
                assert(!row->as_1d);
            }
            const bool depth = row->bind & PIPE_BIND_DEPTH_STENCIL;
            const enum pipe_format pick = st_choice(screen, row, targets[t]);
            /* A rectangle: the float and sRGB forms and depth are claimed, every
             * other row falls back to the BGRA8 or BGRX8 image that a frame
             * renders (an FBO with an RGB5_A1 or ALPHA8 rectangle). Dropping
             * a claim, or adding a sampled-only one for such a row, changes
             * the pick. */
            if (targets[t] == PIPE_TEXTURE_RECT && pick != row->rect)
                fprintf(stderr, "st: %s on a rectangle picks %s, not %s\n", row->gl,
                        util_format_name(pick), util_format_name(row->rect));
            assert(targets[t] != PIPE_TEXTURE_RECT || pick == row->rect);
            if (depth && targets[t] == PIPE_TEXTURE_3D)
                continue;
            if (depth && targets[t] == PIPE_TEXTURE_CUBE) {
                assert(!pick);
                ++*gaps;
                continue;
            }
            if (row->renderbuffer && targets[t] == PIPE_TEXTURE_3D)
                assert(pick == PIPE_FORMAT_B8G8R8A8_UNORM || pick == PIPE_FORMAT_B8G8R8X8_UNORM);
            assert(strcmp(row->gl, "GL_RGB5") || targets[t] != PIPE_TEXTURE_2D ||
                   pick == PIPE_FORMAT_B5G5R5X1_UNORM);
            assert(strcmp(row->gl, "GL_RGB5_A1") || targets[t] != PIPE_TEXTURE_2D ||
                   pick == PIPE_FORMAT_B5G5R5A1_UNORM);
            /* Z16 is claimed for 2D textures alone: there GL_DEPTH_COMPONENT16 is Z16, on a 1D
             * texture Z24X8 (a rectangle's is asserted above) */
            assert(strcmp(row->gl, "GL_DEPTH_COMPONENT16") || targets[t] != PIPE_TEXTURE_2D ||
                   pick == PIPE_FORMAT_Z16_UNORM);
            assert(strcmp(row->gl, "GL_DEPTH_COMPONENT16") || targets[t] != PIPE_TEXTURE_1D ||
                   pick == PIPE_FORMAT_Z24X8_UNORM);
            if (!pick)
                fprintf(stderr, "st: %s on target %u has no pipe format\n", row->gl, targets[t]);
            assert(pick);
            if (!st_created(pick, targets[t], PIPE_BIND_SAMPLER_VIEW | (depth ? row->bind : 0u)))
                fprintf(stderr, "st: %s on target %u picks %s, which has no texture\n", row->gl,
                        targets[t], util_format_name(pick));
            assert(st_created(pick, targets[t], PIPE_BIND_SAMPLER_VIEW | (depth ? row->bind : 0u)));
            /* st's framebuffer check asks for a 2D render target of the attachment's format
             * whatever its target (fbobject.c do_validate_attachment): a volume of a format the
             * screen renders in 2D gives a complete framebuffer on its slices, so the pick must
             * render there too, or every draw into the slice is skipped */
            if (targets[t] == PIPE_TEXTURE_3D &&
                screen->is_format_supported(screen, pick, PIPE_TEXTURE_2D, 0, 0,
                                            PIPE_BIND_RENDER_TARGET) &&
                !screen->is_format_supported(screen, pick, PIPE_TEXTURE_3D, 0, 0,
                                             PIPE_BIND_RENDER_TARGET)) {
                fprintf(stderr,
                        "st: %s on a volume picks %s, complete on a slice but no slice "
                        "target\n",
                        row->gl, util_format_name(pick));
                ++*slice_gaps;
            }
            picks++;
        }
    return picks;
}

int main(void)
{
    static char exact[] = "poulsback";
    static char prefix[] = "poulsback-extra";
    static char nul_name[] = "pouls\0ack";
    static char wrong[] = "i915";

    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1); /* no file in the caller's home */
    assert(poulsback_drm_identify(-1) == POULSBACK_DRM_INVALID_FD);
    assert(query_count == 0 && free_count == 0);
    query_fails = 1;
    assert(poulsback_drm_identify(7) == POULSBACK_DRM_QUERY_FAILED);
    assert(query_count == 1 && free_count == 0);
    query_fails = 0;
    fixture.name = NULL;
    fixture.name_len = 9;
    assert(poulsback_drm_identify(7) == POULSBACK_DRM_OTHER_DRIVER);
    fixture.name = wrong;
    fixture.name_len = 4;
    assert(poulsback_drm_identify(7) == POULSBACK_DRM_OTHER_DRIVER);
    fixture.name = prefix;
    fixture.name_len = (int)strlen(prefix);
    assert(poulsback_drm_identify(7) == POULSBACK_DRM_OTHER_DRIVER);
    fixture.name = nul_name;
    fixture.name_len = 9;
    assert(poulsback_drm_identify(7) == POULSBACK_DRM_OTHER_DRIVER);
    fixture.name = exact;
    fixture.name_len = 8;
    assert(poulsback_drm_identify(7) == POULSBACK_DRM_OTHER_DRIVER);
    fixture.name_len = 9;
    assert(!gpu_queries); /* another driver's ioctl 59 is never called */
    assert(poulsback_drm_identify(7) == POULSBACK_DRM_NATIVE_UNQUALIFIED);
    /* SGX535 is the core of a kernel without the query */
    gpu_error = EINVAL;
    assert(poulsback_drm_identify(7) == POULSBACK_DRM_NATIVE_UNQUALIFIED);
    gpu_error = EACCES;
    assert(poulsback_drm_identify(7) == POULSBACK_DRM_QUERY_FAILED);
    gpu_error = 0;
    /* no screen on a core without an engine; one on either core that has it */
    gpu_fixture.caps = 0;
    assert(poulsback_drm_identify(7) == POULSBACK_DRM_OTHER_CORE);
    assert(!poulsback_drm_screen_create(7, NULL) && !domain_creates);
    gpu_fixture.caps = POULSBACK_GPU_CAP_ENGINE;
    gpu_fixture.core_id = POULSBACK_GPU_CORE_SGX545;
    assert(poulsback_drm_identify(7) == POULSBACK_DRM_NATIVE_UNQUALIFIED);
    gpu_fixture.core_id = POULSBACK_GPU_CORE_SGX535;
    assert(gpu_queries == 6);
    domain_fails = true;
    assert(!poulsback_drm_screen_create(7, NULL));
    assert(domain_creates == 1 && !domain_destroys && !domain_screen);
    assert(query_count == 13 && free_count == 12);
    domain_fails = false;
    struct pipe_screen *screen = poulsback_drm_screen_create(7, NULL);
    assert(screen && screen == domain_screen && domain_creates == 2);
    /* The published screen wraps context creation to drop Mesa's hints. */
    assert(screen->caps.packed_uniforms && screen->caps.accelerated &&
           screen->caps.user_vertex_buffers && screen->context_create != poulsback_context_create);
    assert(screen->shader_caps[MESA_SHADER_FRAGMENT].max_const_buffer0_size == 16384u &&
           screen->get_screen_fd(screen) == 7 && screen->is_format_supported);
    /* The device's PCI ids and an integrated UMA GPU. Both screens created so far freed the device
     * they read. */
    assert(screen->caps.vendor_id == 0x8086 && screen->caps.device_id == 0x8108 &&
           screen->caps.uma && screen->caps.device_type == PIPE_DEVICE_TYPE_INTEGRATED_GPU &&
           device_frees == 2);
    /* The context serves GL_POLYGON_STIPPLE itself (st/mesa adds no stipple variant), and
     * st/mesa does not throttle texture uploads with flushes of its own. */
    assert(screen->caps.polygon_stipple && !screen->caps.max_texture_upload_memory_budget);
    static const struct {
        unsigned vendor, device;
        const char *name;
    } names[] = {
        {0x8086, 0x8108, "Intel(R) GMA 500 (PowerVR SGX535) Poulsback"},
        {0x8086, 0x8109, "Intel(R) GMA 500 (PowerVR SGX535) Poulsback"},
        {0x8086, 0x4100, "Intel(R) GMA 600 (PowerVR SGX535) Poulsback"},
        {0x8086, 0x4107, "Intel(R) GMA 600 (PowerVR SGX535) Poulsback"},
        {0x8086, 0x4108, "Intel(R) GMA 600 (PowerVR SGX535) Poulsback"},
        {0x8086, 0x0be0, "Intel(R) GMA 3600/3650 (PowerVR SGX545) Poulsback"},
        {0x8086, 0x0bef, "Intel(R) GMA 3600/3650 (PowerVR SGX545) Poulsback"},
        {0x8086, 0x4109, "poulsback"},
        {0xffff, 0x8108, "poulsback"},
    };
    for (unsigned i = 0; i < ARRAY_SIZE(names); i++) {
        struct pipe_screen test = {
            .caps = {.vendor_id = names[i].vendor, .device_id = names[i].device}};
        assert(!strcmp(screen->get_name(&test), names[i].name));
    }
    for (unsigned id = 0x4101; id < 0x4107; id++) {
        struct pipe_screen test = {.caps = {.vendor_id = 0x8086, .device_id = id}};
        assert(!strcmp(screen->get_name(&test), "Intel(R) GMA 600 (PowerVR SGX535) Poulsback"));
    }
    /* Plain glGetIntegerv reaches these with no extension check. */
    {
        char uuid[PIPE_UUID_SIZE] = {0}, zero[PIPE_UUID_SIZE] = {0};
        const uint32_t pci[PIPE_UUID_SIZE / 4] = {1, 2, 3, 4};
        screen->get_driver_uuid(screen, uuid);
        assert(!strcmp(uuid, "poulsback"));
        memset(uuid, 0, sizeof(uuid));
        screen->get_device_uuid(screen, uuid);
        assert(!memcmp(uuid, pci, sizeof(uuid)) && device_frees == 3);
        memset(uuid, 0, sizeof(uuid));
        device_fixture.bustype = DRM_BUS_USB;
        screen->get_device_uuid(screen, uuid);
        assert(!memcmp(uuid, zero, sizeof(uuid)) && device_frees == 4);
        device_fixture.bustype = DRM_BUS_PCI;
        device_error = -ENODEV;
        screen->get_device_uuid(screen, uuid);
        assert(!memcmp(uuid, zero, sizeof(uuid)) && device_frees == 4);
        device_error = 0;
        assert(screen->get_device_node_mask(screen) == 1);
    }
    /* A cap-gated hook is NULL exactly when its cap is off: Mesa calls it only
     * after its own check of the cap (one gating cap per hook). The resource
     * domain, stubbed here, installs none of them. */
#define GATED(hook, cap)                                                                           \
    {                                                                                              \
        #hook, #cap, offsetof(struct pipe_screen, hook), offsetof(struct pipe_caps, cap),          \
            sizeof(((struct pipe_caps *)0)->cap)                                                   \
    }
    {
        static const struct {
            const char *hook, *cap;
            size_t hook_at, cap_at, cap_size;
        } gated[] = {GATED(get_sample_pixel_grid, programmable_sample_locations),
                     GATED(get_timestamp, query_timestamp),
                     GATED(resource_from_user_memory, resource_from_user_memory),
                     GATED(create_fence_win32, fence_signal),
                     GATED(query_memory_info, query_memory_info),
                     GATED(memobj_create_from_handle, memobj),
                     GATED(memobj_destroy, memobj),
                     GATED(resource_from_memobj, memobj),
                     GATED(get_sparse_texture_virtual_page_size, max_sparse_texture_size),
                     GATED(create_vertex_state, draw_vertex_state),
                     GATED(vertex_state_destroy, draw_vertex_state)};
        for (unsigned k = 0; k < ARRAY_SIZE(gated); k++) {
            const unsigned char *cap = (const unsigned char *)&screen->caps + gated[k].cap_at;
            const void *hook = *(void *const *)((const char *)screen + gated[k].hook_at);
            bool on = false;
            for (size_t b = 0; b < gated[k].cap_size; b++)
                on |= cap[b] != 0;
            if (!hook != !on)
                fprintf(stderr, "hook %s is %s with cap %s %s\n", gated[k].hook,
                        hook ? "set" : "NULL", gated[k].cap, on ? "on" : "off");
            assert(!hook == !on);
        }
    }
    /* AMD_performance_monitor's entry points reach these with no extension
     * check; empty answers leave the extension off. */
    assert(!screen->get_driver_query_info(screen, 0, NULL) &&
           !screen->get_driver_query_group_info(screen, 0, NULL) &&
           !screen->caps.performance_monitor);
    /* So does glReleaseClientPointerRangeMESA; with no heap nothing is reclaimed and the
     * caller's range stays as it was. */
    {
        static uint8_t client[64];
        struct pipe_clientptr_range range = {.start = client, .size = sizeof(client)};
        assert(!screen->caps.map_client_pointer && screen->clientptr_range_reclaim &&
               !screen->clientptr_range_reclaim(screen, NULL, true, &range) &&
               range.start == client && range.size == sizeof(client));
    }
    /* Robust contexts: the reset query and the robust buffer access promise go together, so EGL
     * creates them (egl_dri2.c reads both caps) as GLX does; st's flags for one reach the
     * context as robust and lost on reset, its hints dropped. */
    assert(screen->caps.device_reset_status_query && screen->caps.robust_buffer_access_behavior);
    context_allowed = true;
    assert(screen->context_create(screen, NULL,
                                  PIPE_CONTEXT_PREFER_THREADED | PIPE_CONTEXT_ROBUST_BUFFER_ACCESS |
                                      PIPE_CONTEXT_LOSE_CONTEXT_ON_RESET) ==
               (struct pipe_context *)&context_flags &&
           context_flags ==
               (PIPE_CONTEXT_ROBUST_BUFFER_ACCESS | PIPE_CONTEXT_LOSE_CONTEXT_ON_RESET));
    /* a refused one is reported with its own error, the screen's first resource error beside it */
    {
        char said[256] = "";
        FILE *file = tmpfile();
        fflush(stderr);
        const int saved = dup(STDERR_FILENO);
        assert(file && saved >= 0 && dup2(fileno(file), STDERR_FILENO) >= 0);
        context_error = ENOSPC;
        const bool made = screen->context_create(screen, NULL, 0) != NULL;
        context_error = 0;
        fflush(stderr);
        dup2(saved, STDERR_FILENO);
        close(saved);
        rewind(file);
        assert(!made && fgets(said, sizeof(said), file) && strstr(said, "failed; error -28 (") &&
               strstr(said, "resource error -16)"));
        fclose(file);
    }
    context_allowed = false;
    /* st lowers two-sided colour into the fragment program */
    assert(!screen->caps.two_sided_color);
    /* One colour buffer: st takes MaxDrawBuffers and MaxColorAttachments from this cap, so
     * every MRT entry point is a GL error in Mesa and only the window system's front-and-back
     * draw, which the fan-out splits, has two. No multisample format of any target (alpha to
     * coverage and to one): st sets those flags only on a multisample draw buffer. These asserts
     * guard the premises of that, not the GL entry points' errors. */
    assert(screen->caps.max_render_targets == 1);
    for (unsigned f = 1; f < PIPE_FORMAT_COUNT; ++f)
        for (unsigned samples = 2; samples <= 16; samples *= 2)
            for (unsigned bind = PIPE_BIND_DEPTH_STENCIL; bind <= PIPE_BIND_RENDER_TARGET;
                 bind <<= 1)
                assert(!screen->is_format_supported(screen, (enum pipe_format)f, PIPE_TEXTURE_2D,
                                                    samples, samples, bind));
    /* CSOs are per context: a share group's contexts get their own shaders */
    assert(!screen->caps.shareable_shaders);
    /* texture coordinates keep their TEX slots: st's glDrawTex program writes TEX0 */
    assert(screen->caps.tgsi_texcoord);
    /* a 2D colour format is admitted, and a rectangle texture as a 2D one of
     * one level: Mesa exposes rectangle textures to every driver, and
     * without a format for them _mesa_choose_texture_format asserts; st
     * normalizes their coordinates (texrect off) */
    assert(screen->is_format_supported(screen, PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET));
    assert(screen->is_format_supported(screen, PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_TEXTURE_RECT, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET) &&
           screen->is_format_supported(screen, PIPE_FORMAT_B8G8R8X8_UNORM, PIPE_TEXTURE_RECT, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_TEXTURE_2D_ARRAY,
                                        0, 0, PIPE_BIND_SAMPLER_VIEW) &&
           !screen->caps.texrect);
    /* the 8-bit forms are sampled only, in 2D, cube and 3D (A8 not in 3D); the 16-bit ones
     * render too, and have no 3D claim (st stores those volumes as BGRA8 or BGRX8, whose slices
     * render). RGBA4 has no 3D claim: st asks for every
     * internal format that maps to it (GL_RGBA2, GL_RGB4, GL_RGBA4, GL_RGBA
     * with 4_4_4_4) with a render target first (st_format.c:1416-1435), which
     * the BGRA8 3D claim meets, so a 3D sampler claim would have no GL path */
    assert(screen->is_format_supported(screen, PIPE_FORMAT_L8_UNORM, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW) &&
           screen->is_format_supported(screen, PIPE_FORMAT_L8A8_UNORM, PIPE_TEXTURE_CUBE, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_L8_UNORM, PIPE_TEXTURE_2D, 0, 0,
                                        PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET) &&
           screen->is_format_supported(screen, PIPE_FORMAT_B5G6R5_UNORM, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_B4G4R4A4_UNORM, PIPE_TEXTURE_3D, 0, 0,
                                        PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_B5G5R5A1_UNORM, PIPE_TEXTURE_3D, 0, 0,
                                        PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_A8_UNORM, PIPE_TEXTURE_3D, 0, 0,
                                        PIPE_BIND_SAMPLER_VIEW) &&
           /* R8 and R8G8 (video planes, st's bitmaps, texture_rg) are sampled and rendered in 2D
            * only (MONO8, MONO16): no cube or 3D target */
           screen->is_format_supported(screen, PIPE_FORMAT_R8_UNORM, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET) &&
           screen->is_format_supported(screen, PIPE_FORMAT_R8G8_UNORM, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_R8_UNORM, PIPE_TEXTURE_CUBE, 0, 0,
                                        PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_R8G8_UNORM, PIPE_TEXTURE_3D, 0, 0,
                                        PIPE_BIND_RENDER_TARGET) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_NV12, PIPE_TEXTURE_2D, 0, 0,
                                        PIPE_BIND_SAMPLER_VIEW));
    /* A rectangle is a 2D texture of one level. Of the sampled forms only the
     * two float and the two sRGB ones are claimed, sampled only: st has no BGRA8
     * fallback for them. A8, L8, LA8, I8 and the 16-bit forms stay refused so that st
     * picks the BGRA8 or BGRX8 image, which an FBO can render (a RGB5_A1 or
     * ALPHA8 rectangle texture attached to a framebuffer). No compressed
     * rectangle (GL has none). */
    assert(screen->is_format_supported(screen, PIPE_FORMAT_R16G16B16A16_FLOAT, PIPE_TEXTURE_RECT, 0,
                                       0, PIPE_BIND_SAMPLER_VIEW) &&
           screen->is_format_supported(screen, PIPE_FORMAT_R32G32B32A32_FLOAT, PIPE_TEXTURE_RECT, 0,
                                       0, PIPE_BIND_SAMPLER_VIEW) &&
           screen->is_format_supported(screen, PIPE_FORMAT_B8G8R8A8_SRGB, PIPE_TEXTURE_RECT, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW) &&
           screen->is_format_supported(screen, PIPE_FORMAT_B8G8R8X8_SRGB, PIPE_TEXTURE_RECT, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_R16G16B16A16_FLOAT, PIPE_TEXTURE_RECT,
                                        0, 0, PIPE_BIND_RENDER_TARGET) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_A8_UNORM, PIPE_TEXTURE_RECT, 0, 0,
                                        PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_L8A8_UNORM, PIPE_TEXTURE_RECT, 0, 0,
                                        PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_B5G6R5_UNORM, PIPE_TEXTURE_RECT, 0, 0,
                                        PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_B5G5R5A1_UNORM, PIPE_TEXTURE_RECT, 0, 0,
                                        PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_DXT1_RGB, PIPE_TEXTURE_RECT, 0, 0,
                                        PIPE_BIND_SAMPLER_VIEW));
    /* Window-system binds (display target, scanout, shared, linear) only on 2D images: DRI,
     * GBM, EGL and st ask for them with a 2D target; 1D and rectangle BGRA8/BGRX8 keep their
     * sampler and render claims. No compressed 1D: st never picks one and GL refuses a
     * compressed 1D image. */
    {
        static const enum pipe_texture_target flat[] = {PIPE_TEXTURE_1D, PIPE_TEXTURE_RECT};
        static const enum pipe_format bgra[] = {PIPE_FORMAT_B8G8R8A8_UNORM,
                                                PIPE_FORMAT_B8G8R8X8_UNORM};
        static const unsigned winsys[] = {PIPE_BIND_DISPLAY_TARGET, PIPE_BIND_SCANOUT,
                                          PIPE_BIND_SHARED, PIPE_BIND_LINEAR};
        static const enum pipe_format dxt[] = {PIPE_FORMAT_DXT1_RGB,   PIPE_FORMAT_DXT1_RGBA,
                                               PIPE_FORMAT_DXT3_RGBA,  PIPE_FORMAT_DXT5_RGBA,
                                               PIPE_FORMAT_DXT1_SRGB,  PIPE_FORMAT_DXT1_SRGBA,
                                               PIPE_FORMAT_DXT3_SRGBA, PIPE_FORMAT_DXT5_SRGBA};
        for (unsigned t = 0; t < 2; t++)
            for (unsigned f = 0; f < 2; f++) {
                assert(
                    screen->is_format_supported(screen, bgra[f], flat[t], 0, 0,
                                                PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET));
                for (unsigned b = 0; b < 4; b++)
                    assert(
                        !screen->is_format_supported(screen, bgra[f], flat[t], 0, 0, winsys[b]) &&
                        screen->is_format_supported(screen, bgra[f], PIPE_TEXTURE_2D, 0, 0,
                                                    winsys[b]));
            }
        for (unsigned f = 0; f < 8; f++)
            assert(!screen->is_format_supported(screen, dxt[f], PIPE_TEXTURE_1D, 0, 0,
                                                PIPE_BIND_SAMPLER_VIEW) &&
                   screen->is_format_supported(screen, dxt[f], PIPE_TEXTURE_2D, 0, 0,
                                               PIPE_BIND_SAMPLER_VIEW) == (f < 4));
    }
    /* Depth attachments sample the stored D24S8 planes, of 1D, 2D and
     * rectangle textures; no cube. Z16 is a view of them: a 2D texture or
     * attachment, and it pairs with the 32-bit colour formats. */
    assert(screen->is_format_supported(screen, PIPE_FORMAT_Z24X8_UNORM, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW) &&
           screen->is_format_supported(screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_Z24X8_UNORM, PIPE_TEXTURE_CUBE, 0, 0,
                                        PIPE_BIND_SAMPLER_VIEW) &&
           screen->is_format_supported(screen, PIPE_FORMAT_Z16_UNORM, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_DEPTH_STENCIL) &&
           screen->is_format_supported(screen, PIPE_FORMAT_Z16_UNORM, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_Z16_UNORM, PIPE_TEXTURE_2D, 0, 0,
                                        PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SHARED) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_Z16_UNORM, PIPE_TEXTURE_2D, 2, 2,
                                        PIPE_BIND_DEPTH_STENCIL) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_Z16_UNORM, PIPE_TEXTURE_1D, 0, 0,
                                        PIPE_BIND_DEPTH_STENCIL) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_Z16_UNORM, PIPE_TEXTURE_RECT, 0, 0,
                                        PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_Z16_UNORM, PIPE_TEXTURE_CUBE, 0, 0,
                                        PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW) &&
           screen->caps.mixed_color_depth_bits);
    assert(screen->is_format_supported(screen, PIPE_FORMAT_Z24X8_UNORM, PIPE_TEXTURE_RECT, 0, 0,
                                       PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_Z24X8_UNORM, PIPE_TEXTURE_RECT, 2, 2,
                                        PIPE_BIND_DEPTH_STENCIL) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_Z24X8_UNORM, PIPE_TEXTURE_RECT, 0, 0,
                                        PIPE_BIND_SHARED) &&
           screen->is_format_supported(screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_TEXTURE_RECT, 0,
                                       0, PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_TEXTURE_CUBE, 0,
                                        0, PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_Z32_FLOAT, PIPE_TEXTURE_RECT, 0, 0,
                                        PIPE_BIND_SAMPLER_VIEW));
    /* A8 2D textures are render targets (MONO8), L8 ones not */
    assert(screen->is_format_supported(screen, PIPE_FORMAT_A8_UNORM, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_L8_UNORM, PIPE_TEXTURE_2D, 0, 0,
                                        PIPE_BIND_RENDER_TARGET) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_A8_UNORM, PIPE_TEXTURE_CUBE, 0, 0,
                                        PIPE_BIND_RENDER_TARGET));
    /* occlusion queries: the ISP's visibility counters */
    assert(screen->caps.occlusion_query);
    /* a draw samples up to a frame fragment's sixteen textures, of which GL reports eight */
    assert(screen->shader_caps[MESA_SHADER_FRAGMENT].max_texture_samplers == 8 &&
           screen->shader_caps[MESA_SHADER_FRAGMENT].max_sampler_views == 16);
    /* the vertex stage's limits are the backend's, and its shaders come as NIR */
    {
        const struct pipe_shader_caps *vs = &screen->shader_caps[MESA_SHADER_VERTEX];
        /* The instruction limit counts ARB vec4 instructions: at least the 128 that
         * ARB_vertex_program asks, and so many of 16 entries each fit, with room for the
         * program's fixed code */
        assert(vs->max_instructions >= 128u &&
               vs->max_instructions * 16u + 128u <= SGX535_VERTEX_MAX_INSTRUCTIONS + 1u &&
               vs->max_alu_instructions == vs->max_instructions &&
               vs->max_temps == SGX535_VERTEX_TEMPS &&
               vs->supported_irs == 1u << PIPE_SHADER_IR_NIR);
        /* the published vertex texture units (explicit-LOD 2D reads): those whose every read
         * made in USE still links, of the program's units */
        assert(vs->max_texture_samplers == POULSBACK_VERTEX_TEXTURE_UNITS &&
               vs->max_sampler_views == POULSBACK_VERTEX_TEXTURE_UNITS &&
               POULSBACK_VERTEX_TEXTURE_UNITS <= SGX535_VERTEX_SAMPLERS);
        /* The whole constant buffer a context binds, in bytes: GL 2.0 asks for 512
         * components; indexed uniforms are loads, not st's if-else trees. */
        assert(vs->max_const_buffer0_size == POULSBACK_VERTEX_UNIFORM_BYTES &&
               vs->max_const_buffer0_size >= 512u * 4u && vs->indirect_const_addr);
    }
    /* an indexed uniform of the fragment stage reaches the backend as an indexed load, not as
     * st's if-else trees */
    assert(screen->shader_caps[MESA_SHADER_FRAGMENT].indirect_const_addr);
    /* ARB_fragment_program's limits of the fragment stage are these caps (st_extensions.c reads
     * max_tex_instructions, max_tex_indirections and max_inputs): at least its minimums of 24,
     * 4 and 10. A texture instruction is an instruction and an indirection a texture instruction,
     * so neither exceeds the one above it; the attributes are the backend's varyings. Eight
     * indirections at most: st turns the GLSL linker's varying packing on above that (scalar
     * varyings are compacted by nir_opt_varyings either way). */
    {
        const struct pipe_shader_caps *fs = &screen->shader_caps[MESA_SHADER_FRAGMENT];
        /* vec4 instructions, as the vertex stage's, at least ARB_fragment_program's 72 */
        assert(fs->max_instructions >= 72u &&
               fs->max_instructions * 4u + 256u <= SGX535_FS_MAX_INSTRUCTIONS);
        assert(fs->max_tex_instructions >= 24 && fs->max_tex_instructions <= fs->max_instructions &&
               fs->max_tex_indirections >= 4 && fs->max_tex_indirections <= 8 &&
               fs->max_tex_indirections <= fs->max_tex_instructions && fs->max_inputs >= 10 &&
               fs->max_inputs == SGX535_FS_MAX_VARYINGS);
    }
    /* half floats are filtered, floats not */
    assert(screen->caps.texture_half_float_linear && !screen->caps.texture_float_linear);
    /* float textures are sampled, not rendered (st's OES_texture_float) */
    assert(screen->is_format_supported(screen, PIPE_FORMAT_R16G16B16A16_FLOAT, PIPE_TEXTURE_2D, 0,
                                       0, PIPE_BIND_SAMPLER_VIEW) &&
           screen->is_format_supported(screen, PIPE_FORMAT_R32G32B32A32_FLOAT, PIPE_TEXTURE_3D, 0,
                                       0, PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_R32G32B32A32_FLOAT, PIPE_TEXTURE_2D, 0,
                                        0, PIPE_BIND_RENDER_TARGET));
    /* Points: aliased sizes 1 to 16 as EMGD advertises (create_vs clamps every gl_PointSize to
     * them, test_blitter_fs.c), smooth ones too; st lowers glPointSize into a
     * user program (point_size_fixed). */
    assert(screen->caps.min_point_size == 1.0f && screen->caps.max_point_size == 16.0f &&
           screen->caps.min_point_size_aa == 1.0f && screen->caps.max_point_size_aa == 16.0f &&
           screen->caps.point_size_fixed == PIPE_POINT_SIZE_LOWER_USER_ONLY);
    /* The LOD bias is what the texture word carries: DOUTT0's six-bit field holds
     * 31 + the bias in eighths, -3.875 (field 0) to +4 (63). The cap is the
     * magnitude both signs reach, so -cap is the field's low end and +cap one
     * eighth below its high end (GL 2.1 needs 2.0); a bias past the field clamps,
     * it does not wrap. */
    {
        const float max = screen->caps.max_texture_lod_bias;
        const float bias[] = {-max - 0.125f, -max,         -2.0f,   0.0f,    2.0f,
                              max,           max + 0.125f, 1.0e30f, -1.0e30f};
        static const unsigned field[] = {0, 0, 15, 31, 47, 62, 63, 63, 0};
        struct sgx535_texture_layout layout;
        struct sgx535_texture_sampler sampler = {
            .wrap = {SGX535_WRAP_REPEAT, SGX535_WRAP_REPEAT, SGX535_WRAP_REPEAT},
            .mip_filter = SGX535_MIP_NEAREST};
        const struct sgx535_texture_view view = {0, 6, 0};
        struct sgx_texture_words words;
        assert(max >= 2.0f);
        assert(sgx535_texture_layout_init(&layout, SGX535_TEXTURE_2D, SGX535_TEXEL_R8G8B8A8_UNORM,
                                          64, 64, 1, 6, false) == SGX535_TEXTURE_OK);
        for (unsigned k = 0; k < ARRAY_SIZE(bias); k++) {
            sampler.lod_bias = bias[k];
            assert(sgx535_texture_words(&layout, &sampler, &view, 0x60340000, &words) ==
                       SGX535_TEXTURE_OK &&
                   (words.word[0] >> 21 & 63u) == field[k]);
        }
    }
    /* every advertised texture has a layout (the cross-check) */
    {
        const unsigned layouts = caps_layouts(screen);
        printf("poulsback-loader: %u advertised textures have layouts\n", layouts);
        assert(layouts >= 60);
    }
    {
        unsigned gaps, slice_gaps;
        const unsigned picks = st_choices(screen, &gaps, &slice_gaps);
        printf("poulsback-loader: %u Mesa format picks, %u named gaps, %u slice gaps\n", picks,
               gaps, slice_gaps);
        assert(picks == 132 && gaps == 4 && !slice_gaps);
    }
    /* 1D textures are 2D ones of height 1 (GL 1.0's; Mesa asserts a format
     * for them), sampled and rendered */
    assert(screen->is_format_supported(screen, PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_TEXTURE_1D, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET) &&
           screen->is_format_supported(screen, PIPE_FORMAT_L8_UNORM, PIPE_TEXTURE_1D, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW) &&
           screen->is_format_supported(screen, PIPE_FORMAT_Z24X8_UNORM, PIPE_TEXTURE_1D, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW));
    /* DXT 2D and cube textures are sampled, not rendered (st's S3TC) */
    assert(screen->is_format_supported(screen, PIPE_FORMAT_DXT1_RGB, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW) &&
           screen->is_format_supported(screen, PIPE_FORMAT_DXT5_RGBA, PIPE_TEXTURE_CUBE, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_DXT3_RGBA, PIPE_TEXTURE_3D, 0, 0,
                                        PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_DXT1_RGBA, PIPE_TEXTURE_2D, 0, 0,
                                        PIPE_BIND_RENDER_TARGET));
    /* but not their sRGB forms, in any target: GL 2.1 takes them with S3TC, and st decodes
     * them into B8G8R8A8_SRGB (patches/s3tc-srgb-fallback.patch) */
    {
        static const enum pipe_format srgb_dxt[] = {PIPE_FORMAT_DXT1_SRGB, PIPE_FORMAT_DXT1_SRGBA,
                                                    PIPE_FORMAT_DXT3_SRGBA, PIPE_FORMAT_DXT5_SRGBA};
        static const enum pipe_texture_target targets[] = {PIPE_TEXTURE_2D, PIPE_TEXTURE_CUBE,
                                                           PIPE_TEXTURE_RECT, PIPE_TEXTURE_3D};
        for (unsigned f = 0; f < 4; f++)
            for (unsigned t = 0; t < 4; t++)
                assert(!screen->is_format_supported(screen, srgb_dxt[f], targets[t], 0, 0,
                                                    PIPE_BIND_SAMPLER_VIEW));
    }
    /* sRGB textures are sampled (decoded by the sampler), not rendered */
    assert(screen->is_format_supported(screen, PIPE_FORMAT_B8G8R8A8_SRGB, PIPE_TEXTURE_2D, 0, 0,
                                       PIPE_BIND_SAMPLER_VIEW) &&
           !screen->is_format_supported(screen, PIPE_FORMAT_B8G8R8A8_SRGB, PIPE_TEXTURE_2D, 0, 0,
                                        PIPE_BIND_RENDER_TARGET));
    /* st/mesa as st_context.c sets it up on this screen: the sRGB S3TC formats GL takes through
     * EXT_texture_sRGB fall back to a CPU decode into B8G8R8A8_SRGB (the screen samples no
     * R8G8B8A8_SRGB), a texture the layer makes in every target GL takes them in; the other
     * S3TC formats stay native (patches/s3tc-srgb-fallback.patch). */
    {
        struct st_context st = {
            .screen = screen,
            .has_s3tc = screen->is_format_supported(screen, PIPE_FORMAT_DXT5_RGBA, PIPE_TEXTURE_2D,
                                                    0, 0, PIPE_BIND_SAMPLER_VIEW),
            .has_s3tc_srgb = screen->is_format_supported(
                screen, PIPE_FORMAT_DXT5_SRGBA, PIPE_TEXTURE_2D, 0, 0, PIPE_BIND_SAMPLER_VIEW)};
        static const mesa_format srgb_s3tc[] = {MESA_FORMAT_SRGB_DXT1, MESA_FORMAT_SRGBA_DXT1,
                                                MESA_FORMAT_SRGBA_DXT3, MESA_FORMAT_SRGBA_DXT5},
                                 s3tc[] = {MESA_FORMAT_RGB_DXT1, MESA_FORMAT_RGBA_DXT1,
                                           MESA_FORMAT_RGBA_DXT3, MESA_FORMAT_RGBA_DXT5};
        assert(st.has_s3tc && !st.has_s3tc_srgb);
        for (unsigned f = 0; f < 4; f++) {
            assert(st_compressed_format_fallback(&st, srgb_s3tc[f]) &&
                   st_mesa_format_to_pipe_format(&st, srgb_s3tc[f]) == PIPE_FORMAT_B8G8R8A8_SRGB);
            assert(!st_compressed_format_fallback(&st, s3tc[f]) &&
                   st_mesa_format_to_pipe_format(&st, s3tc[f]) == (enum pipe_format)s3tc[f]);
        }
        assert(st_created(PIPE_FORMAT_B8G8R8A8_SRGB, PIPE_TEXTURE_2D, PIPE_BIND_SAMPLER_VIEW) &&
               st_created(PIPE_FORMAT_B8G8R8A8_SRGB, PIPE_TEXTURE_CUBE, PIPE_BIND_SAMPLER_VIEW));
    }
    assert(screen->fence_reference && screen->fence_finish && screen->fence_get_fd);
    ledger_dump(screen);
    screen->destroy(screen);
    assert(!domain_screen && domain_destroys == 1 && query_count == 14 && free_count == 13);
    /* An fd that names no PCI device (another bus, or none) leaves the ids at
     * Mesa's 0xffffffff, unknown; the GPU stays a UMA one. */
    for (unsigned k = 0; k < 2; k++) {
        device_fixture.bustype = k ? DRM_BUS_PCI : DRM_BUS_USB;
        device_error = k ? -ENODEV : 0;
        screen = poulsback_drm_screen_create(7, NULL);
        assert(screen && screen->caps.vendor_id == UINT32_MAX &&
               screen->caps.device_id == UINT32_MAX && screen->caps.uma);
        screen->destroy(screen);
    }
    device_fixture.bustype = DRM_BUS_PCI;
    device_error = 0;
    /* The memory size is the kernel's limit in whole MiB, and the memory query answers the limit and
     * the room of that moment in KiB. A kernel without the query leaves the size unknown, 0, and the
     * query out, and nothing is printed. */
    static const struct {
        uint64_t bytes;
        unsigned mib;
    } limits[] = {{0, 0}, {288u << 20, 288}, {(133u << 20) - 4096u, 132}, {4096, 0}};
    for (unsigned k = 0; k < ARRAY_SIZE(limits); k++) {
        FILE *file = tmpfile();
        fflush(stderr);
        const int saved = dup(STDERR_FILENO);
        assert(file && saved >= 0 && dup2(fileno(file), STDERR_FILENO) >= 0);
        budget_bytes = limits[k].bytes;
        budget_queries = 0;
        screen = poulsback_drm_screen_create(7, NULL);
        fflush(stderr);
        dup2(saved, STDERR_FILENO);
        close(saved);
        assert(screen && budget_queries == 1 && screen->caps.video_memory == limits[k].mib &&
               !lseek(fileno(file), 0, SEEK_END));
        fclose(file);
        assert(screen->caps.query_memory_info == !!limits[k].bytes &&
               !screen->query_memory_info == !limits[k].bytes);
        for (budget_free_bytes = limits[k].bytes; budget_free_bytes; budget_free_bytes /= 3) {
            const struct pipe_memory_info want = {
                .total_device_memory = (unsigned)(limits[k].bytes / 1024),
                .avail_device_memory = (unsigned)(budget_free_bytes / 1024)};
            struct pipe_memory_info info;
            memset(&info, 0xff, sizeof(info));
            screen->query_memory_info(screen, &info);
            assert(!memcmp(&info, &want, sizeof(info)));
        }
        screen->destroy(screen);
    }
    return 0;
}

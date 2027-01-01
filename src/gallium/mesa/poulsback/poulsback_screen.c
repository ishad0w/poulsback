// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_public.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_context.h"
#include "poulsback_extensions.h"
#include "poulsback_metrics.h"
#include "poulsback_resource.h"
#include "poulsback_texture.h"
#include "poulsback_fence.h"
#include "poulsback_frame.h"
#include "poulsback_nir.h"
#include "poulsback_vertex.h"
#include "pipe/p_screen.h"
#include "tgsi/tgsi_exec.h"
#include "util/build_id.h"
#include "util/disk_cache.h"
#include "util/hex.h"
#include "util/mesa-blake3.h"
#include "util/os_misc.h"
#include "util/u_screen.h"
#include "util/xmlconfig.h"
#include "util/format/u_format.h"
#include "sgx535_fs.h"
#include "sgx535_vertex.h"
#include "poulsback_refuse.h"
#include <errno.h>
#include <stdio.h>
#include <xf86drm.h>
/* What glGetProgramivARB reports and Mesa's parser enforces (arb-instruction-limit.patch), in vec4
 * instructions, which both backends scalarize. The vertex stage's 4095 entries hold so many of most
 * instructions. They do not hold as many compares of two variables, SLT and SGE with 32 entries
 * each, or reads of `c[a.x + n]`, and dozens of parameters that are each read again much later can
 * need more than the 64 temporaries: such a program loads, and its draws are skipped with the
 * reason. The fragment stage's are a quarter of its entries, less a sixteenth of them for the
 * program's fixed code and for the instructions that take more than four. The extensions' minimums
 * are 128 vertex and 72 fragment instructions. */
#define ARB_VERTEX_INSTRUCTIONS 192u
#define ARB_FRAGMENT_INSTRUCTIONS (SGX535_FS_MAX_INSTRUCTIONS / 4u - 128u)
_Static_assert(ARB_VERTEX_INSTRUCTIONS >= 128u && ARB_FRAGMENT_INSTRUCTIONS >= 72u,
               "the ARB limits keep their minimums");
#include <stdlib.h>
#include <string.h>

struct poulsback_screen {
    struct pipe_screen base;
    struct poulsback_resource_domain *resources;
    struct disk_cache *programs;
    int fd;
    /* the driconf options of these names; the second is also set for swapped_depth_droppers */
    bool keep_swapped_depth, drop_swapped_depth;
};
static const char *name(struct pipe_screen *s)
{
    if (s->caps.vendor_id == 0x8086) {
        if (poulsback_gma500(s))
            return "Intel(R) GMA 500 (PowerVR SGX535) Poulsback";
        if (s->caps.device_id >= 0x4100 && s->caps.device_id <= 0x4108)
            return "Intel(R) GMA 600 (PowerVR SGX535) Poulsback";
        if (s->caps.device_id >= 0x0be0 && s->caps.device_id <= 0x0bef)
            return "Intel(R) GMA 3600/3650 (PowerVR SGX545) Poulsback";
    }
    return "poulsback";
}
static const char *vendor(struct pipe_screen *s)
{
    (void)s;
    return "poulsback";
}
static int screen_fd(struct pipe_screen *base)
{
    return ((struct poulsback_screen *)base)->fd;
}
static void destroy(struct pipe_screen *base)
{
    struct poulsback_screen *s = (struct poulsback_screen *)base;
    /* a domain with live resources or contexts, or in HOLD, keeps its screen */
    poulsback_metrics_bind(base, false);
    if (poulsback_resource_domain_destroy(s->resources))
        return;
    disk_cache_destroy(s->programs); /* after its queued writes */
    free(s);
}
/* Mesa's cache of linked GLSL programs on disk (docs/internals/mesa/index.md#program-cache). The
 * key holds the build id of the library this code is in, the chip, and NIR_SKIP, which drops
 * compiler passes in a build with assertions and is in none of Mesa's own keys. Without a build id
 * there is no cache: Mesa's substitute, the file's time, can be the same for two builds. */
static struct disk_cache *open_programs(struct pipe_screen *screen)
{
    const struct build_id_note *build = build_id_find_nhdr_for_addr(open_programs);
    const char *skip = os_get_option("NIR_SKIP");
    blake3_hasher hash;
    uint8_t digest[BLAKE3_KEY_LEN];
    char id[BLAKE3_HEX_LEN];
    if (!build || !build_id_length(build))
        return NULL;
    _mesa_blake3_init(&hash);
    _mesa_blake3_update(&hash, build_id_data(build), build_id_length(build));
    if (skip)
        _mesa_blake3_update(&hash, skip, strlen(skip));
    _mesa_blake3_final(&hash, digest);
    mesa_bytes_to_hex(id, digest, sizeof(digest));
    return disk_cache_create(name(screen), id, screen->caps.device_id);
}
static struct disk_cache *programs(struct pipe_screen *screen)
{
    return ((struct poulsback_screen *)screen)->programs;
}
/* The formats, their storage and how they are read and rendered:
 * docs/internals/mesa/resources.md#surface-and-sampler-ownership. */
static bool is_format_supported(struct pipe_screen *s, enum pipe_format format,
                                enum pipe_texture_target target, unsigned samples,
                                unsigned storage_samples, unsigned bind)
{
    const unsigned color = PIPE_BIND_RENDER_TARGET | PIPE_BIND_DISPLAY_TARGET | PIPE_BIND_SCANOUT |
                           PIPE_BIND_SHARED | PIPE_BIND_LINEAR | PIPE_BIND_SAMPLER_VIEW;
    const unsigned buffer = PIPE_BIND_VERTEX_BUFFER | PIPE_BIND_INDEX_BUFFER |
                            PIPE_BIND_CONSTANT_BUFFER | PIPE_BIND_VERTEX_STATE;
    (void)s;
    if (samples > 1 || storage_samples > 1)
        return false;
    /* Reads of sRGB S3TC filtered across levels or cube faces have no form
     * (docs/internals/mesa/resources.md#gamma-and-dxt-decoding). st decodes such uploads into
     * B8G8R8A8_SRGB instead (patches/s3tc-srgb-fallback.patch). */
    if (target != PIPE_BUFFER && util_format_is_s3tc(format) && util_format_is_srgb(format))
        return false;
    /* Vertex buffers: st's u_vbuf converts doubles to F32. The packed 10-bit and
     * 10F/11F/11F vertex formats have no path, so their extensions stay hidden. */
    if (target == PIPE_BUFFER)
        return !(bind & ~buffer) &&
               (!(bind & PIPE_BIND_VERTEX_BUFFER) || poulsback_vertex_element(format));
    /* 2D only: they render as the PBE's MONO8 and MONO16 (poulsback_frame.h) */
    if (format == PIPE_FORMAT_R8_UNORM || format == PIPE_FORMAT_R8G8_UNORM)
        return target == PIPE_TEXTURE_2D &&
               !(bind & ~(PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET));
    /* EMGD's 16-bit forms, rendered in 2D and cube faces too (the PBE packs them), its 8-bit forms,
     * DXT and float planes, sampled only (poulsback_texture.h). A8 renders too, in 2D (MONO8). */
    if (format != PIPE_FORMAT_B8G8R8A8_UNORM && format != PIPE_FORMAT_B8G8R8X8_UNORM &&
        poulsback_texture_texel(format)) {
        const bool packed =
            format == PIPE_FORMAT_B5G6R5_UNORM || format == PIPE_FORMAT_B5G5R5A1_UNORM ||
            format == PIPE_FORMAT_B5G5R5X1_UNORM || format == PIPE_FORMAT_B4G4R4A4_UNORM;
        /* A rectangle takes the float and sRGB forms only, sampled: st has no fallback format for
         * them, and the others pick BGRA8 or BGRX8, which a frame can render. */
        const bool rect =
            target == PIPE_TEXTURE_RECT &&
            (format == PIPE_FORMAT_R16G16B16A16_FLOAT || format == PIPE_FORMAT_R32G32B32A32_FLOAT ||
             format == PIPE_FORMAT_B8G8R8A8_SRGB || format == PIPE_FORMAT_B8G8R8X8_SRGB);
        /* No 3D claim for the formats that a 2D framebuffer renders: st's framebuffer check asks
         * for a 2D render target whatever the attachment's target, so a volume of theirs would make
         * complete framebuffers on slices without a target. st stores those volumes as BGRA8 or
         * BGRX8, whose slices render. */
        return (target == PIPE_TEXTURE_2D ||
                (target == PIPE_TEXTURE_1D && !util_format_is_compressed(format)) ||
                target == PIPE_TEXTURE_CUBE || rect ||
                (target == PIPE_TEXTURE_3D && !util_format_is_compressed(format) && !packed &&
                 format != PIPE_FORMAT_A8_UNORM)) &&
               !(bind & ~(PIPE_BIND_SAMPLER_VIEW |
                          (packed && target != PIPE_TEXTURE_3D ? PIPE_BIND_RENDER_TARGET : 0u) |
                          (format == PIPE_FORMAT_A8_UNORM && target == PIPE_TEXTURE_2D
                               ? PIPE_BIND_RENDER_TARGET
                               : 0u)));
    }
    if (target == PIPE_TEXTURE_CUBE || target == PIPE_TEXTURE_3D)
        return (format == PIPE_FORMAT_B8G8R8A8_UNORM || format == PIPE_FORMAT_B8G8R8X8_UNORM) &&
               !(bind & ~(PIPE_BIND_SAMPLER_VIEW | PIPE_BIND_RENDER_TARGET));
    if (!poulsback_texture_flat(target))
        return false;
    /* DRI, GBM, EGL and st ask for the window-system binds with a 2D target only */
    if (format == PIPE_FORMAT_B8G8R8A8_UNORM || format == PIPE_FORMAT_B8G8R8X8_UNORM)
        return !(bind &
                 ~(target == PIPE_TEXTURE_2D ? color
                                             : PIPE_BIND_RENDER_TARGET | PIPE_BIND_SAMPLER_VIEW));
    /* Sampled as their stored depth planes, which have no cube form. Z16 is a view of the planes,
     * 2D only. */
    if (format == PIPE_FORMAT_Z24X8_UNORM || format == PIPE_FORMAT_Z24_UNORM_S8_UINT ||
        (format == PIPE_FORMAT_Z16_UNORM && target == PIPE_TEXTURE_2D))
        return !(bind & ~(0u | PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW));
    return false;
}
/* NULL when FD names no PCI device; the caller frees it with drmFreeDevice. */
static drmDevicePtr pci_device(int fd)
{
    drmDevicePtr device;
    if (drmGetDevice2(fd, 0, &device))
        return NULL;
    if (device->bustype != DRM_BUS_PCI) {
        drmFreeDevice(&device);
        return NULL;
    }
    return device;
}
/* The kernel's limit for ordinary buffers and what is free of it now
 * (docs/internals/kernel/memory.md#backing-budget); false on a kernel without the query. */
static bool memory_budget(struct pipe_screen *screen, struct poulsback_bo_budget *budget)
{
    *budget = (struct poulsback_bo_budget){.abi = POULSBACK_BO_ABI};
    return !drmIoctl(screen_fd(screen), DRM_IOCTL_PB_BO_BUDGET, budget);
}
/* GL_NVX_gpu_memory_info and GL_ATI_meminfo, in KiB. There is one kind of memory and no eviction.
 * Memory that this process keeps for its next buffers counts as used, as in the kernel's account,
 * so a program can have somewhat more than the free figure says. */
static void query_memory_info(struct pipe_screen *screen, struct pipe_memory_info *info)
{
    struct poulsback_bo_budget budget;
    *info = (struct pipe_memory_info){0};
    if (!memory_budget(screen, &budget))
        return;
    info->total_device_memory = (unsigned)(budget.ordinary_bytes >> 10);
    info->avail_device_memory = (unsigned)(budget.ordinary_free_bytes >> 10);
}
/* Shader and uniform limits: docs/internals/compiler/index.md. */
static void init_caps(struct pipe_screen *screen)
{
    struct pipe_caps *c = (struct pipe_caps *)&screen->caps;
    struct pipe_shader_caps *fs =
        (struct pipe_shader_caps *)&screen->shader_caps[MESA_SHADER_FRAGMENT];
    struct pipe_shader_caps *vs =
        (struct pipe_shader_caps *)&screen->shader_caps[MESA_SHADER_VERTEX];
    struct poulsback_bo_budget budget;
    drmDevicePtr pci;
    u_init_pipe_screen_caps(screen, 1);
    /* An fd that names no PCI device keeps Mesa's 0xffffffff, unknown. */
    pci = pci_device(screen_fd(screen));
    if (pci) {
        c->vendor_id = pci->deviceinfo.pci->vendor_id;
        c->device_id = pci->deviceinfo.pci->device_id;
        drmFreeDevice(&pci);
    }
    /* without the kernel's answer the size stays 0, unknown, and the two GL extensions off */
    if (memory_budget(screen, &budget)) {
        c->video_memory = (unsigned)(budget.ordinary_bytes >> 20);
        c->query_memory_info = true;
        screen->query_memory_info = query_memory_info;
    }
    c->uma = true;
    c->device_type = PIPE_DEVICE_TYPE_INTEGRATED_GPU;
    /* a job's fence is exported as a kernel sync-file (EGL_ANDROID_native_fence_sync) */
    c->native_fence_fd = true;
    c->max_vertex_buffers = SGX535_VERTEX_INPUTS;
    /* copied into the draw stream before the draw returns */
    c->user_vertex_buffers = true;
    c->ignores_index_bounds = true; /* it scans the indices itself: index_range */
    c->packed_uniforms = true;
    /* ES2 gets them as OES_standard_derivatives (docs/internals/compiler/fragment.md) */
    c->fragment_shader_derivatives = true;
    c->fragment_shader_texture_lod = true; /* GL_ARB_shader_texture_lod, desktop GL only */
    /* Read-only arrays stay in the shader: the fragment backend reads them from memory, not from
     * the bounded uniform space (docs/internals/compiler/index.md). */
    c->prefer_imm_arrays_as_constbuf = false;
    c->npot_textures = true;
    /* the ISP's visibility counters (poulsback_context_query.c) */
    c->occlusion_query = true;
    /* the texture unit filters RGBA16F, and USE filters RGBA32F, on one level */
    c->texture_half_float_linear = true;
    /* st then enables ARB_framebuffer_object
     * (docs/internals/mesa/resources.md#mixed-framebuffers) */
    c->mixed_framebuffer_sizes = true;
    /* st then enables EXT/ARB_texture_swizzle. glamor sets GL_TEXTURE_SWIZZLE_A on its GL_R8
     * pixmaps whenever ARB_texture_rg is present, and aborts on the GL error without it. */
    c->texture_swizzle = true;
    /* Mesa exposes rectangle textures to every driver; without the cap st normalizes their
     * coordinates */
    c->texrect = false;
    /* GBM and the DRI image loader allocate window buffers through dma-bufs */
    c->dmabuf = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT;
    /* invalidate_resource takes buffers, so glBufferData without data keeps its resource */
    c->invalidate_buffer = true;
    /* buffers map per transfer */
    c->buffer_map_persistent_coherent = false;
    /* A mapped buffer delays or refuses a vertex fetch unless its transfers spare the fetched bytes
     * (buffer_cpu_locked in poulsback_resource.c). Without the cap vbo unmaps a display list's
     * internal map after its CPU loopback, so the next replay can fetch it. */
    c->allow_mapped_buffers_during_execution = false;
    c->supported_prim_modes = BITFIELD_MASK(MESA_PRIM_POLYGON + 1);
    c->supported_prim_modes_with_restart = 0;
    /* No upload throttle, unlike Mesa's 64 MiB default: st would flush and wait inside a run of
     * texture uploads, cutting frames that the context splits only at its own capacity limits. Not
     * measured with such a run. */
    c->max_texture_upload_memory_budget = 0;
    /* Mesa converts texels in a map of the texture. PIPE_TEXTURE_TRANSFER_BLIT would make each
     * upload that converts (BGRA8 into BGRX8, a light map) a staging texture and a blit, a draw
     * that first loads the whole target. A large read of a write-combined image is staged
     * (staged_read); a compressed texture is read by a blit either way. */
    c->texture_transfer_modes = 0;
    /* The loss reaches robust contexts as an unknown reset (poulsback_lost.h). The second cap
     * promises that a robust context's draws read inside their buffers or are skipped, and that
     * indexed reads are masked to their copies
     * (docs/internals/mesa/index.md#robustness-and-device-loss). EGL creates robust contexts only
     * with it. */
    c->device_reset_status_query = true;
    c->robust_buffer_access_behavior = true;
    /* a context finds a CSO only in its own list, so st makes one per context of a share group */
    c->shareable_shaders = false;
    c->blend_equation_separate = true;
    /* Without the cap st lets the fragment program pick the back colour by gl_FrontFacing, and
     * never sets the rasterizer's light_twoside. */
    c->two_sided_color = false;
    /* the context's own fragment variant (docs/internals/mesa/draw-state.md#polygon-stipple);
     * without the cap st would make variants too */
    c->polygon_stipple = true;
    /* st lowers each enabled plane into the vertex program as CLIP_DIST outputs, which the MTE
     * clips (docs/internals/mesa/draw-state.md#user-clip-planes); set_clip_state is never called */
    c->clip_planes = 0;
    /* Without a convention st stops on any shader that reads gl_FragCoord. The backend delivers
     * GL's lower-left origin at pixel centres. */
    c->fs_coord_origin_lower_left = true;
    c->fs_coord_pixel_center_half_integer = true;
    /* the context's own quad, not st's draw with its clear shaders */
    c->clear_scissored = true;
    /* Z16 is a view of the D24S8 planes, so a 16-bit depth config needs no 16-bit colour */
    c->mixed_color_depth_bits = true;
    c->max_texture_2d_size = 2048;
    /* cube faces of 512 and 128 slices */
    c->max_texture_3d_levels = 8;
    c->max_texture_cube_levels = 10;
    c->generate_mipmap = true;
    c->max_texture_array_layers = 0;
    /* DOUTT0 carries the LOD bias as 31 + eighths of a level in six bits (sgx535_texture_words.c):
     * -3.875 to +4. GL has one magnitude for both signs, so the smaller; GL 2.1 needs 2.0. */
    c->max_texture_lod_bias = 31.0f / 8.0f;
    c->rasterizer_subpixel_bits = 4;
    /* Aliased lines from 1 to 16 pixels as EMGD advertises (ISPA 31:28 holds the width - 1); smooth
     * lines are drawn as these. */
    c->min_line_width = c->min_line_width_aa = 1.0f;
    c->max_line_width = c->max_line_width_aa = (float)POULSBACK_LINE_WIDTH_MAX;
    /* Aliased points from 1 to 16 as EMGD advertises; the hardware draws any size, so create_vs
     * clamps every gl_PointSize to the range. A smooth point's square is one pixel larger. */
    c->min_point_size = c->min_point_size_aa = POULSBACK_POINT_SIZE_MIN;
    c->max_point_size = c->max_point_size_aa = POULSBACK_POINT_SIZE_MAX;
    /* st lowers glPointSize into a clamped uniform store in a user program */
    c->point_size_fixed = PIPE_POINT_SIZE_LOWER_USER_ONLY;
    c->point_size_granularity = c->line_width_granularity = 0.1f;
    /* Keeps the TEX slots in st's own shaders: glDrawTex's vertex program then writes TEX0, which
     * the fixed-function fragment program reads, where it would write VAR0, which no program reads.
     * sprite_coord_enable then holds the GL_COORD_REPLACE units alone, without gl_PointCoord's bit
     * 8. */
    c->tgsi_texcoord = true;
    tgsi_exec_init_shader_caps(vs);
    /* Mesa's ARB program parser refuses a program with more declared temporaries, though the
     * backend allocates its registers by liveness. The constant buffer is the whole one a context
     * binds. */
    vs->max_instructions = vs->max_alu_instructions = ARB_VERTEX_INSTRUCTIONS;
    vs->max_temps = SGX535_VERTEX_TEMPS;
    vs->supported_irs = 1 << PIPE_SHADER_IR_NIR;
    vs->max_const_buffer0_size = POULSBACK_VERTEX_UNIFORM_BYTES;
    /* temporaries: memory words or if-else trees; uniforms: the draw's copy of the buffer */
    vs->indirect_temp_addr = true;
    vs->indirect_const_addr = true;
    /* integers are whole floats in both stages (integer-precision.patch) */
    vs->integers_as_floats = true;
    /* st calls the setter for every advertised slot, and the context binds no shader buffers,
     * images or atomics. The number of samplers is the units that still link when each is read in
     * USE (poulsback_vertex.h). */
    vs->max_shader_buffers = vs->max_shader_images = 0;
    vs->max_hw_atomic_counters = vs->max_hw_atomic_counter_buffers = 0;
    vs->max_texture_samplers = vs->max_sampler_views = POULSBACK_VERTEX_TEXTURE_UNITS;
    vs->max_const_buffers = 1;
    _Static_assert(2u * POULSBACK_FRAGMENT_UNIFORM_BYTES == 4u * SGX535_FS_UNIFORM_DWORDS,
                   "the fragment adapter reads what the screen reports and state behind it");
    /* ARB_fragment_program needs at least 24 texture instructions, 4 indirections and 10
     * attributes. A texture read costs only instructions and constants, so the program's size
     * bounds it. The indirections stay at 8, since more would turn on the GLSL linker's varying
     * packing (st_extensions.c). Not measured: its layouts through the backend. */
    *fs = (struct pipe_shader_caps){.max_instructions = ARB_FRAGMENT_INSTRUCTIONS,
                                    .max_alu_instructions = ARB_FRAGMENT_INSTRUCTIONS,
                                    .max_tex_instructions = ARB_FRAGMENT_INSTRUCTIONS,
                                    .max_tex_indirections = 8,
                                    .max_control_flow_depth = 0,
                                    .max_inputs = SGX535_FS_MAX_VARYINGS,
                                    .max_outputs = 1,
                                    .max_const_buffer0_size = POULSBACK_FRAGMENT_UNIFORM_BYTES,
                                    .max_const_buffers = 1,
                                    .max_temps = 64,
                                    .indirect_temp_addr = true,
                                    /* an indexed load from the draw's copy of the buffer, or
                                     * selects */
                                    .indirect_const_addr = true,
                                    /* what GL reports; a program links with as many as a draw
                                     * takes (linked-samplers.patch). Programs that size themselves
                                     * by the report would read more textures than the pixel PDS
                                     * issues, at several times the cost of a pixel. */
                                    .max_texture_samplers = 8,
                                    .max_sampler_views = POULSBACK_FRAME_FRAGMENT_TEXTURES,
                                    /* Mesa pairs packed uniforms with native integers; the compiler
                                     * refuses the integer operations it lacks */
                                    .integers = true,
                                    .integers_as_floats = true,
                                    .supported_irs = 1 << PIPE_SHADER_IR_NIR};
}
/* The hints change nothing here; other flags are refused. */
static struct pipe_context *published_context_create(struct pipe_screen *base, void *priv,
                                                     unsigned flags)
{
    const unsigned hints = PIPE_CONTEXT_PREFER_THREADED | PIPE_CONTEXT_HIGH_PRIORITY |
                           PIPE_CONTEXT_LOW_PRIORITY | PIPE_CONTEXT_REALTIME_PRIORITY |
                           PIPE_CONTEXT_NO_LOD_BIAS;
    struct pipe_context *c = poulsback_context_create(base, priv, flags & ~hints);
    if (!c)
        fprintf(stderr,
                "poulsback: context: create with flags 0x%x failed; error %d (the screen's first "
                "resource error %d)\n",
                flags, -errno,
                poulsback_resource_domain_error(((struct poulsback_screen *)base)->resources));
    else
        poulsback_context_swapped_depth(c, ((struct poulsback_screen *)base)->keep_swapped_depth,
                                        ((struct poulsback_screen *)base)->drop_swapped_depth);
    return c;
}
/* st calls these for GL_DRIVER_UUID_EXT, GL_DEVICE_UUID_EXT and GL_DEVICE_NODE_MASK_EXT without an
 * extension check. No memory object shares anything by them. */
static void driver_uuid(struct pipe_screen *base, char *uuid)
{
    static const char id[PIPE_UUID_SIZE] = "poulsback";
    (void)base;
    memcpy(uuid, id, sizeof(id));
}
/* the PCI address, or the caller's zeroes */
static void device_uuid(struct pipe_screen *base, char *uuid)
{
    drmDevicePtr device = pci_device(screen_fd(base));
    if (!device)
        return;
    const drmPciBusInfo *pci = device->businfo.pci;
    const uint32_t id[PIPE_UUID_SIZE / 4] = {pci->domain, pci->bus, pci->dev, pci->func};
    memcpy(uuid, id, sizeof(id));
    drmFreeDevice(&device);
}
static uint32_t device_node_mask(struct pipe_screen *base)
{
    (void)base;
    return 1;
}
/* AMD_performance_monitor's entry points call these without an extension check. No counters and no
 * groups keep the performance_monitor cap off. */
static int no_driver_query(struct pipe_screen *base, unsigned index,
                           struct pipe_driver_query_info *info)
{
    (void)base, (void)index, (void)info;
    return 0;
}
static int no_driver_query_group(struct pipe_screen *base, unsigned index,
                                 struct pipe_driver_query_group_info *info)
{
    (void)base, (void)index, (void)info;
    return 0;
}
/* glReleaseClientPointerRangeMESA calls this without an extension check; there is no heap
 * (map_client_pointer is off). */
static bool no_clientptr_range(struct pipe_screen *base, struct pipe_clientptr_heap *heap,
                               bool reclaim_all, struct pipe_clientptr_range *range)
{
    (void)base, (void)heap, (void)reclaim_all, (void)range;
    return false;
}
static void identity_init(struct pipe_screen *screen)
{
    screen->get_driver_uuid = driver_uuid;
    screen->get_device_uuid = device_uuid;
    screen->get_device_node_mask = device_node_mask;
    screen->get_driver_query_info = no_driver_query;
    screen->get_driver_query_group_info = no_driver_query_group;
    screen->clientptr_range_reclaim = no_clientptr_range;
}
static struct pipe_screen *screen_create(int fd)
{
    struct poulsback_screen *s = calloc(1, sizeof(*s));
    int ret;
    if (!s)
        return NULL;
    s->fd = fd;
    poulsback_nir_screen_init(&s->base);
    init_caps(&s->base);
    ret = poulsback_resource_domain_create(&s->base, fd, &s->resources);
    if (ret) {
        fprintf(stderr, "poulsback: screen: resource domain: %s (%d)\n", strerror(-ret), ret);
        free(s);
        return NULL;
    }
    ret = poulsback_fence_screen_init(&s->base);
    if (ret) {
        fprintf(stderr, "poulsback: screen: fences: %s (%d)\n", strerror(-ret), ret);
        if (!poulsback_resource_domain_destroy(s->resources))
            free(s);
        return NULL;
    }
    s->base.destroy = destroy;
    s->base.get_name = name;
    s->base.get_vendor = vendor;
    s->base.get_device_vendor = vendor;
    identity_init(&s->base);
    s->base.context_create = published_context_create;
    s->base.get_screen_fd = screen_fd;
    s->base.is_format_supported = is_format_supported;
    s->programs = open_programs(&s->base);
    s->base.get_disk_shader_cache = programs;
    return &s->base;
}

/* A switch of driinfo_poulsback.h in the cache that poulsback_extensions_configure filled. */
static bool driver_option(const struct pipe_screen_config *config, const char *option)
{
    const struct driOptionCache *cache = config ? config->options : NULL;
    return cache && cache->info && driCheckOption(cache, option, DRI_BOOL) &&
           driQueryOptionb(cache, option);
}
/* The clients of the Quake III engine. Each of their 3D views clears the depth and stencil that it
 * uses, and their 2D pictures lie at depth 0 and draw where that is not farther than what is there,
 * so these pass against anything (docs/internals/mesa/frames.md#programs-that-never-need-old-depth). */
static const char *const swapped_depth_droppers[] = {"ioquake3", "ioquake3_opengl2", "openarena"};

struct pipe_screen *poulsback_drm_screen_create(int fd, const struct pipe_screen_config *config)
{
    enum poulsback_drm_identity identity = poulsback_drm_identify(fd);
    if (identity != POULSBACK_DRM_NATIVE_UNQUALIFIED) {
        fprintf(stderr,
                "poulsback: screen: fd %d is no GPU that this driver draws on (identity %d)\n", fd,
                identity);
        return NULL;
    }
    if (poulsback_extensions_configure(config)) {
        fprintf(stderr, "poulsback: screen: extension override: out of memory\n");
        return NULL;
    }
    struct pipe_screen *screen = screen_create(fd);
    if (screen) {
        struct poulsback_screen *s = (struct poulsback_screen *)screen;
        s->keep_swapped_depth = driver_option(config, "poulsback_keep_swapped_depth");
        s->drop_swapped_depth =
            driver_option(config, "poulsback_drop_swapped_depth") ||
            poulsback_program_among(swapped_depth_droppers, ARRAY_SIZE(swapped_depth_droppers));
    }
    return screen;
}

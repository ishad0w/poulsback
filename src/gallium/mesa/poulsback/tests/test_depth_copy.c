// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Which depth blits take the packed copy (depth_copy_supported in
 * poulsback_context_state.c, included for it): the real function on depth resources the
 * real screen makes, for every pair of Z16, Z24X8 and Z24S8 and the rules around them.
 * The copy itself is test_blitter_fs.c's. The vertex-elements state is checked here too
 * (create_elements): an empty list is a state, not a stopped context; so are the sizes a
 * constant buffer binds (constants). No GPU, GL or device. */
#include "poulsback_bo_uapi.h"
#include "poulsback_exec_uapi.h"
/* the passes of a copy within one attachment (depth_within_passes): util_blitter's draw, the
 * render and the frame submission are the fixture's */
#define util_blitter_is_blit_supported fake_blitter_supported
#define util_blitter_blit fake_blitter_blit
#define poulsback_ws_render_utility fake_render_utility
#define poulsback_ws_render_draws fake_render_draws
#define poulsback_context_flush_frame fake_flush_frame
#include "poulsback_context_state.c"
#undef util_blitter_is_blit_supported
#undef util_blitter_blit
#undef poulsback_ws_render_utility
#undef poulsback_ws_render_draws
#undef poulsback_context_flush_frame
#include <fcntl.h>
#include <xf86drm.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

/* the fake GEM namespace: a depth resource allocates nothing until it is first used */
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
int drmIoctl(int fd, unsigned long request, void *arg)
{
    CHECK(fd >= 0 && arg);
    if (request == DRM_IOCTL_PB_GPU_INFO) {
        errno = EINVAL; /* a kernel from before the query */
        return -1;
    }
    CHECK(request == DRM_IOCTL_PB_DISPLAY_INFO);
    return 0;
}

static const enum pipe_format formats[] = {PIPE_FORMAT_Z16_UNORM, PIPE_FORMAT_Z24X8_UNORM,
                                           PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_FORMAT_Z32_FLOAT};
/* [source][destination]: Z16 and Z24X8 (the same planes, no stencil) are copied into either,
 * Z24S8 into Z24S8 alone, Z32F is no plane */
static const bool packed[4][4] = {
    {1, 1, 0, 0},
    {1, 1, 0, 0},
    {0, 0, 1, 0},
    {0, 0, 0, 0},
};

static struct pipe_resource *make_bound(struct pipe_screen *screen, enum pipe_format format,
                                        unsigned bind)
{
    const struct pipe_resource t = {
        .target = PIPE_TEXTURE_2D,
        .format = format == PIPE_FORMAT_Z32_FLOAT ? PIPE_FORMAT_Z24X8_UNORM : format,
        .width0 = 32,
        .height0 = 32,
        .depth0 = 1,
        .array_size = 1,
        .flags = PIPE_RESOURCE_FLAG_TEXTURING_MORE_LIKELY,
        .bind = bind};
    struct pipe_resource *r = screen->resource_create(screen, &t);
    CHECK(r);
    return r;
}
static struct pipe_resource *make(struct pipe_screen *screen, enum pipe_format format)
{
    return make_bound(screen, format, PIPE_BIND_DEPTH_STENCIL | PIPE_BIND_SAMPLER_VIEW);
}

/* The elements a colour may be read from as bytes (unorm8): four unsigned normalized ones, RGBA or
 * BGRA. st binds an empty element list for a vertex shader that reads no input (its draw fetches a
 * dummy element, test_vertex_elements.c); the limits stay: a list past PIPE_MAX_ATTRIBS or
 * a count without elements is the caller's error. */
static void vertex_elements(void)
{
    struct pipe_screen screen = {0};
    struct poulsback_context c = {.base = {.screen = &screen}};
    const struct pipe_vertex_element one = {.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT};
    struct state *s;
    list_inithead(&c.states);
    s = create_elements(&c.base, 0, NULL);
    CHECK(s && !c.error && s->kind == ELEMENTS && !s->u.ve.count);
    delete_elements(&c.base, s);
    s = create_elements(&c.base, 1, &one);
    CHECK(s && !c.error && s->u.ve.count == 1 && s->u.ve.components[0]);
    delete_elements(&c.base, s);
    static const enum pipe_format mixed[] = {
        PIPE_FORMAT_R32G32B32A32_FLOAT, PIPE_FORMAT_R8G8B8A8_UNORM, PIPE_FORMAT_R8G8B8A8_SNORM,
        PIPE_FORMAT_R8G8B8A8_USCALED,   PIPE_FORMAT_B8G8R8A8_UNORM, PIPE_FORMAT_R16G16B16A16_UNORM,
        PIPE_FORMAT_R8G8_UNORM};
    struct pipe_vertex_element many[ARRAY_SIZE(mixed)] = {0};
    for (unsigned i = 0; i < ARRAY_SIZE(mixed); i++)
        many[i].src_format = mixed[i];
    s = create_elements(&c.base, ARRAY_SIZE(many), many);
    CHECK(s && !c.error && s->u.ve.unorm8 == (1u << 1 | 1u << 4));
    delete_elements(&c.base, s);
    CHECK(list_is_empty(&c.states));
    CHECK(!create_elements(&c.base, 1, NULL) && c.error == -EINVAL);
    c.error = 0;
    CHECK(!create_elements(&c.base, PIPE_MAX_ATTRIBS + 1, &one) && c.error == -EINVAL);
}

/* Either stage binds constant buffer 0 up to POULSBACK_VERTEX_UNIFORM_BYTES: st binds a fragment
 * program's whole parameter list, its state variables too, which can pass the 16 KiB the screen
 * reports. A larger buffer, bytes that are no whole dwords, or a buffer object, which the screen
 * never asks for, stop the context. */
static void constant_buffers(void)
{
    static uint32_t data[POULSBACK_VERTEX_UNIFORM_BYTES / 4u + 1u];
    const mesa_shader_stage stages[2] = {MESA_SHADER_VERTEX, MESA_SHADER_FRAGMENT};
    const unsigned sizes[] = {4100u, 16384u, POULSBACK_VERTEX_UNIFORM_BYTES};
    struct pipe_screen screen = {0};
    struct poulsback_context c = {.base = {.screen = &screen}};
    struct pipe_constant_buffer b = {.user_buffer = data};
    for (unsigned k = 0; k < 2u; k++) {
        for (unsigned i = 0; i < ARRAY_SIZE(sizes); i++) {
            b.buffer_size = sizes[i];
            constants(&c.base, stages[k], 0, &b);
            CHECK(!c.error && c.constant[k].bytes == sizes[i]);
        }
        b.buffer_size = POULSBACK_VERTEX_UNIFORM_BYTES + 4u;
        constants(&c.base, stages[k], 0, &b);
        CHECK(c.error == -EOPNOTSUPP && c.constant[k].bytes == POULSBACK_VERTEX_UNIFORM_BYTES);
        c.error = 0;
        b.buffer_size = 4102u;
        constants(&c.base, stages[k], 0, &b);
        CHECK(c.error == -EOPNOTSUPP);
        c.error = 0;
        constants(&c.base, stages[k], 0, NULL);
        CHECK(!c.error && !c.constant[k].bytes && !c.constant[k].data);
    }
    /* st re-sends unchanged user constants: the same bytes keep the held copy, other bytes or
     * another size take a new one, and a refused call still stops the context */
    b.buffer_size = 64u;
    data[0] = 1u;
    constants(&c.base, MESA_SHADER_FRAGMENT, 0, &b);
    const uint8_t *held = c.constant[1].data;
    CHECK(!c.error && held && c.constant[1].bytes == 64u);
    constants(&c.base, MESA_SHADER_FRAGMENT, 0, &b);
    CHECK(!c.error && c.constant[1].data == held);
    data[0] = 2u;
    constants(&c.base, MESA_SHADER_FRAGMENT, 0, &b);
    CHECK(!c.error && c.constant[1].bytes == 64u && !memcmp(c.constant[1].data, data, 64u));
    b.buffer_size = 32u;
    constants(&c.base, MESA_SHADER_FRAGMENT, 0, &b);
    CHECK(!c.error && c.constant[1].bytes == 32u);
    b.buffer_size = 34u;
    constants(&c.base, MESA_SHADER_FRAGMENT, 0, &b);
    CHECK(c.error == -EOPNOTSUPP && c.constant[1].bytes == 32u);
    c.error = 0;
    struct pipe_resource object = {.target = PIPE_BUFFER, .width0 = 32};
    constants(&c.base, MESA_SHADER_FRAGMENT, 0,
              &(struct pipe_constant_buffer){.buffer = &object, .buffer_size = 32u});
    CHECK(c.error == -EOPNOTSUPP && c.constant[1].bytes == 32u);
    c.error = 0;
    constants(&c.base, MESA_SHADER_FRAGMENT, 0, NULL);
    constants(&c.base, MESA_SHADER_FRAGMENT, 0, NULL);
    CHECK(!c.error && !c.constant[1].bytes && !c.constant[1].data);
    /* an unchanged stencil reference or sample mask keeps the state serial */
    const uint32_t serial = c.state_serial;
    sample_mask(&c.base, c.sample_mask);
    stencil_ref(&c.base, c.stencil_ref);
    CHECK(c.state_serial == serial);
    sample_mask(&c.base, c.sample_mask ^ 1u);
    CHECK(c.state_serial == serial + 1u);
    struct pipe_stencil_ref ref = c.stencil_ref;
    ref.ref_value[1] ^= 1u;
    stencil_ref(&c.base, ref);
    CHECK(c.state_serial == serial + 2u && c.stencil_ref.ref_value[1] == ref.ref_value[1]);
    /* a call without a source is refused before the held copy is compared, at the held size */
    b.buffer_size = 16u;
    constants(&c.base, MESA_SHADER_FRAGMENT, 0, &b);
    CHECK(!c.error && c.constant[1].bytes == 16u);
    struct pipe_constant_buffer none = {.buffer_size = 16u};
    constants(&c.base, MESA_SHADER_FRAGMENT, 0, &none);
    CHECK(c.error == -EINVAL);
    c.error = 0;
    constants(&c.base, MESA_SHADER_FRAGMENT, 0, NULL); /* lets go of the copy */
}

/* A CPU map of planes that exist: none here, the depth resources have no storage yet. */
static unsigned maps;
static void *no_map(struct pipe_context *p, struct pipe_resource *r, unsigned level, unsigned usage,
                    const struct pipe_box *box, struct pipe_transfer **out)
{
    (void)p, (void)r, (void)level, (void)usage, (void)box, (void)out;
    maps++;
    return NULL;
}

/* glBlitFramebuffer(GL_DEPTH_BUFFER_BIT, GL_NEAREST) between disjoint rectangles of a
 * freshly tiled window's Z24S8, its first operation. The route is chosen after the source is
 * prepared (detiled for good), so it takes the packed copy's two passes through a private
 * attachment; never util_blitter's ordinary draw, which would sample its own bound depth and drop
 * the copy. A copy within one attachment the packed copy refuses is no draw either: the CPU copy
 * comes next, whose map fails here, so it writes nothing. A window-to-FBO blit is unchanged: the
 * predicate refuses the tiled source and util_blitter's draw (its sampler view) prepares it. */
static void depth_self_copy(struct pipe_screen *screen, struct pipe_resource *fbo)
{
    struct poulsback_context c = {.base = {.screen = screen, .texture_map = no_map}};
    struct pipe_resource *window =
        make_bound(screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_BIND_DEPTH_STENCIL);
    struct pipe_blit_info info = {
        .src = {.resource = window,
                .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                .box = {.width = 16, .height = 16, .depth = 1}},
        .dst = {.resource = fbo,
                .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                .box = {.x = 16, .y = 16, .width = 16, .height = 16, .depth = 1}},
        .mask = PIPE_MASK_Z,
        .filter = PIPE_TEX_FILTER_NEAREST};
    /* the control: window to FBO keeps util_blitter's draw and leaves the window tiled */
    CHECK(poulsback_resource_depth_tiled(window));
    CHECK(blitter_route(&c, &info) == ROUTE_DRAW && poulsback_resource_depth_tiled(window));
    /* the self-copy: prepared, then the two passes */
    info.dst.resource = window;
    CHECK(blitter_route(&c, &info) == ROUTE_WITHIN);
    CHECK(!poulsback_resource_depth_tiled(window) && !maps && !c.error);
    /* a self-copy the packed copy refuses (a counted query): no ordinary draw */
    c.query_active = (struct poulsback_query *)(uintptr_t)1u; /* only tested for NULL here */
    CHECK(blitter_route(&c, &info) == ROUTE_NONE);
    c.query_active = NULL;
    /* the CPU copy takes it and maps the source first */
    CHECK(!cpu_copy(&c.base, &info) && maps == 1);
    /* a stencil-only self-copy is no depth copy (blitter_reaches refuses it before this) */
    info.mask = PIPE_MASK_S;
    CHECK(blitter_route(&c, &info) == ROUTE_DRAW);
    screen->resource_destroy(screen, window);
}

/* the fixture's passes: each blit's source and destination, a pass that skips (its outcome a
 * capacity skip), the submission that drops its frame (1 the first), a frame open before and
 * whether its submission is refused, and what was counted as skipped */
static struct {
    unsigned blits, flushes, skip_at, drop_at, skips[POULSBACK_METRICS_SKIPS];
    bool open_before, refused_before;
    const struct pipe_resource *src[4], *dst[4];
    struct poulsback_context *c;
} passes;
bool fake_blitter_supported(struct blitter_context *b, const struct pipe_blit_info *info)
{
    (void)b, (void)info;
    return true;
}
void fake_blitter_blit(struct blitter_context *b, const struct pipe_blit_info *info, void *scissor)
{
    (void)b, (void)scissor;
    CHECK(passes.blits < 4u);
    passes.src[passes.blits] = info->src.resource, passes.dst[passes.blits] = info->dst.resource;
    if (++passes.blits == passes.skip_at)
        poulsback_context_outcome(passes.c, -ENOMEM, POULSBACK_METRICS_BLIT);
}
void fake_render_utility(struct poulsback_ws_render *r, bool utility)
{
    (void)r, (void)utility;
}
uint32_t fake_render_draws(struct poulsback_ws_render *r)
{
    (void)r;
    return passes.blits ? passes.blits != passes.skip_at : passes.open_before;
}
int fake_flush_frame(struct poulsback_context *c)
{
    if (++passes.flushes == passes.drop_at)
        poulsback_context_frame_dropped(c, -ENOMEM);
    if (!passes.blits)
        passes.open_before = false;
    return passes.refused_before && !passes.blits ? -ENOMEM : 0;
}
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why);
void __wrap_poulsback_metrics_skipped(enum poulsback_metrics_skip what, const char *why)
{
    (void)why;
    passes.skips[what]++;
}

/* glBlitFramebuffer(GL_DEPTH_BUFFER_BIT) within one attachment: the source into a temporary, its
 * frame submitted, then the temporary into the destination. A first pass that was skipped or
 * whose frame was dropped wrote nothing, so the second never copies the temporary over the
 * destination; the reason goes to the caller, which asks the CPU or counts the blit. A frame open
 * before the blit is submitted first: its drop or refusal is not the passes'. */
static void depth_within_passes(struct pipe_screen *screen, struct pipe_resource *depth)
{
    struct blitter_context blitter = {0};
    struct poulsback_context c = {.base = {.screen = screen}, .blitter = &blitter};
    const struct pipe_blit_info info = {
        .src = {.resource = depth,
                .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                .box = {.width = 8, .height = 8, .depth = 1}},
        .dst = {.resource = depth,
                .format = PIPE_FORMAT_Z24_UNORM_S8_UINT,
                .box = {.x = 16, .y = 16, .width = 8, .height = 8, .depth = 1}},
        .mask = PIPE_MASK_Z,
        .filter = PIPE_TEX_FILTER_NEAREST};
    for (unsigned k = 0; k < 5u; k++) {
        /* the first pass skipped, its frame dropped, both passes, and both passes after an earlier
         * open frame dropped or refused at its submission */
        passes = (__typeof__(passes)){.skip_at = k == 0u ? 1u : 0u,
                                      .drop_at = k == 1u || k == 3u ? 1u : 0u,
                                      .open_before = k >= 3u,
                                      .refused_before = k == 4u,
                                      .c = &c};
        c.skipped = 0, c.capacity[CAPACITY_DROP] = 0;
        const char *why = NULL;
        CHECK(blitter_blit(&c, &info, &why) == (k >= 2u) && !why == (k >= 2u));
        CHECK(!c.error && !c.blitter_refusal && c.skipped == (k == 4u));
        CHECK(!passes.skips[POULSBACK_METRICS_BLIT] &&
              passes.skips[POULSBACK_METRICS_DRAW] == (k == 4u));
        CHECK(passes.src[0] == depth && passes.dst[0] != depth);
        if (k >= 2u)
            CHECK(passes.blits == 2u && passes.flushes == (k == 2u ? 1u : 2u) &&
                  passes.src[1] == passes.dst[0] && passes.dst[1] == depth);
        else
            CHECK(passes.blits == 1u && passes.flushes == k);
    }
}

int main(void)
{
    struct pipe_screen screen = {0};
    struct poulsback_resource_domain *domain;
    struct poulsback_context c = {.base = {.screen = &screen}};
    struct pipe_resource *depth[4];
    unsigned pairs = 0, copies = 0;
    const int fd = open("/dev/zero", O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0 && !poulsback_resource_domain_create(&screen, fd, &domain));
    for (unsigned f = 0; f < ARRAY_SIZE(formats); f++)
        depth[f] = make(&screen, formats[f]);
    for (unsigned s = 0; s < ARRAY_SIZE(formats); s++)
        for (unsigned d = 0; d < ARRAY_SIZE(formats); d++) {
            struct pipe_blit_info info = {
                .src = {.resource = depth[s],
                        .format = formats[s],
                        .box = {.width = 16, .height = 16, .depth = 1}},
                .dst = {.resource = depth[d],
                        .format = formats[d],
                        .box = {.x = 4, .y = 8, .width = 16, .height = 16, .depth = 1}},
                .mask = PIPE_MASK_Z,
                .filter = PIPE_TEX_FILTER_NEAREST};
            CHECK(depth_copy_supported(&c, &info) == packed[s][d]);
            pairs++;
            /* the other rules hold for the pairs that take the copy */
            if (!packed[s][d])
                continue;
            copies++;
            info.mask = PIPE_MASK_ZS;
            CHECK(!depth_copy_supported(&c, &info));
            info.mask = PIPE_MASK_S;
            CHECK(!depth_copy_supported(&c, &info));
            info.mask = PIPE_MASK_Z;
            info.filter = PIPE_TEX_FILTER_LINEAR;
            CHECK(!depth_copy_supported(&c, &info));
            info.filter = PIPE_TEX_FILTER_NEAREST;
            info.src.level = 1;
            CHECK(!depth_copy_supported(&c, &info));
            info.src.level = 0;
            info.dst.box.width = 15;
            CHECK(!depth_copy_supported(&c, &info));
            info.dst.box.width = 16;
            info.dst.box.x = 20;
            CHECK(!depth_copy_supported(&c, &info));
            info.dst.box.x = 4;
            c.depth_copy = &info;
            CHECK(!depth_copy_supported(&c, &info));
            c.depth_copy = NULL;
            CHECK(depth_copy_supported(&c, &info));
        }
    /* A Z24S8 window depth (nothing samples it) has tiled planes, which the copy would sample as
     * rows: it takes the CPU copy as a source; as a destination its draw stores it tiled. */
    {
        struct pipe_resource *window =
            make_bound(&screen, PIPE_FORMAT_Z24_UNORM_S8_UINT, PIPE_BIND_DEPTH_STENCIL);
        const unsigned s8 = 2; /* formats[2]: Z24S8 */
        CHECK(formats[s8] == PIPE_FORMAT_Z24_UNORM_S8_UINT && packed[s8][s8]);
        struct pipe_blit_info info = {
            .src = {.resource = window,
                    .format = formats[s8],
                    .box = {.width = 16, .height = 16, .depth = 1}},
            .dst = {.resource = depth[s8],
                    .format = formats[s8],
                    .box = {.x = 4, .y = 8, .width = 16, .height = 16, .depth = 1}},
            .mask = PIPE_MASK_Z,
            .filter = PIPE_TEX_FILTER_NEAREST};
        CHECK(poulsback_resource_depth_tiled(window) && !depth_copy_supported(&c, &info));
        info.src.resource = depth[s8], info.dst.resource = window;
        CHECK(depth_copy_supported(&c, &info));
        screen.resource_destroy(&screen, window);
    }
    depth_self_copy(&screen, depth[2]);
    depth_within_passes(&screen, depth[2]);
    for (unsigned f = 0; f < ARRAY_SIZE(formats); f++)
        screen.resource_destroy(&screen, depth[f]);
    CHECK(!poulsback_resource_domain_destroy(domain));
    vertex_elements();
    constant_buffers();
    printf("poulsback-depth-copy: %u pairs of source and destination formats, %u take the packed "
           "copy\n",
           pairs, copies);
    return 0;
}

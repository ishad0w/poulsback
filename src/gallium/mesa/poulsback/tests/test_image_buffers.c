// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Exercise the winsys buffer callbacks and their reported cleanup errors, and the pages a
 * window-system image's placement asks for, with modelled BO ioctls. No DRM node or GPU is
 * used. */
#include "poulsback_image.c"

static unsigned checks, creates, closes;
static int close_error;
/* the errors reported (POULSBACK_REFUSED), in order */
static int reported[4];
static unsigned reports;
void __wrap_poulsback_metrics_refused(int e);
void __wrap_poulsback_metrics_refused(int e)
{
    if (reports < ARRAY_SIZE(reported))
        reported[reports] = e;
    reports++;
}
enum { CLASSES = 32, PAGE = 4096, FIRST_IMAGE = 23, IMAGE_RANGE = 512 << 10 };
static struct poulsback_bo_create images[CLASSES + 1]; /* one per class, plus one overflow */
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

int drmIoctl(int fd, unsigned long request, void *arg)
{
    CHECK(fd >= 0);
    if (request == DRM_IOCTL_PB_BO_CREATE &&
        ((struct poulsback_bo_create *)arg)->bo_class == POULSBACK_BO_CLASS_2D) {
        struct poulsback_bo_create *bo = arg;
        unsigned i = 0;
        while (i < ARRAY_SIZE(images) && images[i].size)
            i++;
        CHECK(i < ARRAY_SIZE(images) && bo->size && !(bo->size & 4095u) &&
              bo->size <= (288u << 10));
        bo->handle = FIRST_IMAGE + i;
        bo->gpu_va = bo->handle * IMAGE_RANGE;
        images[i] = *bo;
        return 0;
    }
    if (request == DRM_IOCTL_PB_BO_INFO) {
        struct poulsback_bo_info *bo = arg;
        unsigned i = bo->handle - FIRST_IMAGE;
        CHECK(i < ARRAY_SIZE(images) && images[i].size);
        bo->bo_class = POULSBACK_BO_CLASS_2D;
        bo->size = images[i].size;
        bo->flags = images[i].flags;
        bo->gpu_va = images[i].gpu_va;
        return 0;
    }
    if (request == DRM_IOCTL_GEM_CLOSE && ((struct drm_gem_close *)arg)->handle != 17) {
        unsigned i = ((struct drm_gem_close *)arg)->handle - FIRST_IMAGE;
        CHECK(i < ARRAY_SIZE(images) && images[i].size);
        images[i].size = 0;
        return 0;
    }
    if (request == DRM_IOCTL_PB_BO_CREATE) {
        struct poulsback_bo_create *bo = arg;
        CHECK(bo->bo_class == POULSBACK_BO_CLASS_GENERAL);
        CHECK(bo->size == 4096);
        creates++;
        bo->handle = 17;
        bo->gpu_va = 0x10000;
        bo->mmap_offset = 0;
        return 0;
    }
    CHECK(request == DRM_IOCTL_GEM_CLOSE);
    CHECK(((struct drm_gem_close *)arg)->handle == 17);
    closes++;
    if (close_error) {
        errno = close_error;
        return -1;
    }
    return 0;
}

/* Which pages a window-system image takes (poulsback_resource.c construct): SCANOUT when it may
 * be shown by the primary plane; WC for a BGRX/BGRA Wayland EGL window's (the vendor patch's mark),
 * bound for scanout by a scanout tranche or not; WB for the rest: a GBM buffer, an X11 DRI3 back
 * buffer (bound for scanout, no mark), another format. Each placement's BO: class 2D, flags 0,
 * CPU_WC, or SCANOUT | CPU_WC (no KMS file here), and the image reports its pages as BO_INFO gives
 * them. */
static void placements(void)
{
    /* flippable, Wayland EGL window, BGRX/BGRA */
    CHECK(poulsback_ws_window_placement(false, true, true) == POULSBACK_WS_PLACEMENT_WC);
    CHECK(poulsback_ws_window_placement(false, false, true) == POULSBACK_WS_PLACEMENT_WB);
    CHECK(poulsback_ws_window_placement(false, true, false) == POULSBACK_WS_PLACEMENT_WB);
    CHECK(poulsback_ws_window_placement(true, true, true) == POULSBACK_WS_PLACEMENT_SCANOUT);
    CHECK(poulsback_ws_window_placement(true, false, true) == POULSBACK_WS_PLACEMENT_SCANOUT);

    static const struct {
        enum poulsback_ws_placement placement;
        uint32_t flags;
    } cases[] = {{POULSBACK_WS_PLACEMENT_WB, 0},
                 {POULSBACK_WS_PLACEMENT_WC, POULSBACK_BO_CPU_WC},
                 {POULSBACK_WS_PLACEMENT_SCANOUT, POULSBACK_BO_SCANOUT | POULSBACK_BO_CPU_WC}};
    const struct poulsback_ws_layout layout = {64, 16, 256, POULSBACK_IMAGE_FORMAT_XRGB8888, 0, 0};
    struct poulsback_ws ws = {.fd = 3, .kms_fd = -1};
    CHECK(!pthread_mutex_init(&ws.lock, NULL));
    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        struct poulsback_ws_image *image = NULL;
        CHECK(!poulsback_ws_image_create(&ws, &layout, cases[i].placement, &image));
        CHECK(images[0].size == 4096 && images[0].flags == cases[i].flags);
        CHECK(poulsback_ws_image_write_combined(image) == (cases[i].flags != 0));
        CHECK(!poulsback_ws_image_unref(image) && !ws.images);
    }
    free(ws.own_image); /* as poulsback_ws_destroy does */
    CHECK(!pthread_mutex_destroy(&ws.lock));
}

/* The policy in pages, independently of the allocator's arithmetic. */
static unsigned slots(unsigned pages)
{
    return pages <= 16 ? 4 : pages <= 24 ? 3 : 2;
}

/* Keep all classes live together. The first byte past a page boundary and
 * the last byte of the next page belong to the same storage class. */
static void sampled_classes(struct poulsback_ws *ws)
{
    enum { REPLACEMENT = 160 };
    static uint8_t data[CLASSES * PAGE];
    struct poulsback_ws_image *views[CLASSES + 1][4] = {{0}}, *extra = NULL;
    CHECK(poulsback_ws_pack_sample(ws, data, 1, sizeof(data) + 1, &extra) == -EINVAL && !extra);
    for (unsigned slot = 0; slot < 4; slot++) {
        for (unsigned p = 1; p <= CLASSES; p++) {
            if (slot >= slots(p))
                continue;
            const unsigned span = p * PAGE;
            struct poulsback_ws_image **v = views[p];
            memset(data, (int)(4 * p + slot), span);
            CHECK(!poulsback_ws_pack_sample(ws, data, span, span, &v[slot]));
            CHECK(v[slot]->parent && v[slot]->parent == v[0]->parent);
            CHECK(v[slot]->storage.bytes == span && v[slot]->write_combined);
            CHECK(v[slot]->gpu_va == v[0]->parent->gpu_va + slot * span);
            CHECK(v[slot]->mapping == (uint8_t *)v[0]->parent->mapping + slot * span);
            CHECK(ws->pack[p] == (slot + 1 == slots(p) ? NULL : v[0]->parent));
        }
    }
    for (unsigned p = CLASSES; p; p--) {
        const unsigned span = p * PAGE, count = slots(p), low = span - PAGE + 1;
        struct poulsback_ws_image **v = views[p];
        CHECK(poulsback_ws_image_retained(v[0]) == span * count);
        CHECK(!poulsback_ws_pack_sample(ws, data, low, low, &extra));
        CHECK(extra->storage.handle != v[0]->storage.handle && extra->storage.bytes == span);
        CHECK(ws->pack[p] == extra->parent && !poulsback_ws_image_unref(extra) && !ws->pack[p]);
        for (unsigned i = 0; i < count; i++) {
            memset(data, (int)(4 * p + i), span);
            CHECK(!memcmp(v[i]->mapping, data, span));
        }
        /* Leave both outside slots intact where possible. Refill the holes
         * only after the job using their old contents has finished. */
        const unsigned end = count == 4 ? 3 : 2;
        v[0]->parent->last_use = ws->sequence + 1;
        for (unsigned i = 1; i < end; i++)
            CHECK(!poulsback_ws_image_unref(v[i]));
        CHECK(ws->pack[p] == v[0]->parent);
        ws->sequence++;
        for (unsigned i = 1; i < end; i++) {
            memset(data, (int)(REPLACEMENT + i), low);
            CHECK(!poulsback_ws_pack_sample(ws, data, low, low, &v[i]));
            CHECK(v[i]->parent == v[0]->parent && v[i]->gpu_va == v[0]->gpu_va + i * span);
        }
        CHECK(!ws->pack[p]);
        for (unsigned i = 0; i < count; i++) {
            const bool replaced = i && i < end;
            memset(data, (int)(replaced ? REPLACEMENT + i : 4 * p + i), span);
            CHECK(!memcmp(v[i]->mapping, data, replaced ? low : span));
            if (i)
                CHECK(!poulsback_ws_image_unref(v[i]));
        }
        /* No untouched slot is left. A live job forces a fresh BO even
         * though all but the first view have now been released. */
        CHECK(poulsback_ws_image_retained(v[0]) - span <= (192u << 10));
        v[0]->parent->last_use = ws->sequence + 1;
        memset(data, 0xdd, span);
        CHECK(!poulsback_ws_pack_sample(ws, data, span, span, &extra));
        CHECK(extra->storage.handle != v[0]->storage.handle);
        memset(data, REPLACEMENT + 1, low);
        CHECK(!memcmp((uint8_t *)v[0]->mapping + span, data, low));
        ws->sequence++;
        CHECK(!poulsback_ws_image_unref(extra));
        CHECK(!poulsback_ws_image_unref(v[0]) && !ws->pack[p]);
    }
    CHECK(!ws->images);
    for (unsigned i = 0; i < ARRAY_SIZE(images); i++)
        CHECK(!images[i].size);
}

static void sampled_pages(void)
{
    struct poulsback_ws ws = {.fd = open("/dev/zero", O_RDWR | O_CLOEXEC), .kms_fd = -1};
    CHECK(ws.fd >= 0 && !pthread_mutex_init(&ws.lock, NULL));
    uint8_t a[4097], b[141];
    memset(a, 0x55, sizeof(a));
    memset(b, 0xab, sizeof(b));
    struct poulsback_ws_image *first = NULL, *next = NULL, *third = NULL;
    CHECK(poulsback_ws_pack_sample(&ws, a, sizeof(a), 4096, &first) == -EINVAL && !first);
    CHECK(!poulsback_ws_pack_sample(&ws, a, sizeof(a), 4224, &first));
    CHECK(!poulsback_ws_pack_sample(&ws, b, sizeof(b), 8192, &next));
    CHECK(first->storage.handle == next->storage.handle && ws.images == ws.pack[2]);
    CHECK(first->gpu_va + 8192 == next->gpu_va && ws.pack[2]->refs == 2);
    CHECK(poulsback_ws_image_retained(first) == 32768);
    int fd;
    uint32_t handle;
    CHECK(poulsback_ws_image_export(next, &fd) == -EOPNOTSUPP);
    CHECK(poulsback_ws_image_kms_handle(next, &handle) == -EOPNOTSUPP);
    CHECK(!memcmp(first->mapping, a, sizeof(a)) && !memcmp(next->mapping, b, sizeof(b)));
    CHECK(first->private_texture && next->private_texture && next->write_combined);
    CHECK(!poulsback_ws_image_ref(next));
    ws.pack[2]->last_use = 1;
    CHECK(!poulsback_ws_image_unref(first) && ws.pack[2]->refs == 1);
    CHECK(!poulsback_ws_image_unref(next) && !memcmp(next->mapping, b, sizeof(b)));
    CHECK(!poulsback_ws_pack_sample(&ws, a, sizeof(a), 8192, &third));
    CHECK(third->gpu_va == next->gpu_va + 8192 && !memcmp(next->mapping, b, sizeof(b)));
    ws.sequence = 1;
    CHECK(!poulsback_ws_pack_sample(&ws, a, sizeof(a), 8192, &first));
    CHECK(first->gpu_va + 8192 == next->gpu_va && !memcmp(next->mapping, b, sizeof(b)));
    CHECK(!poulsback_ws_image_unref(first));
    CHECK(!poulsback_ws_image_unref(next) && !poulsback_ws_image_unref(third));
    CHECK(!ws.images && !ws.pack[2]);
    sampled_classes(&ws);
    CHECK(!ws.images && !pthread_mutex_destroy(&ws.lock));
    free(ws.own_image);
    close(ws.fd);
}

int main(void)
{
    sampled_pages();
    placements();
    struct poulsback_ws ws = {0};
    struct poulsback_slab_ops ops;
    struct poulsback_slab_bo bo = {0};
    CHECK(!pthread_mutex_init(&ws.lock, NULL));
    poulsback_ws_buffer_ops(&ws, &ops);
    CHECK(ops.data == &ws && ops.alloc && ops.free);

    /* /dev/null refuses mmap; the allocation error stays primary, while a failed handle close is
     * reported on its own. */
    ws.fd = open("/dev/null", O_RDWR | O_CLOEXEC);
    CHECK(ws.fd >= 0);
    close_error = EIO;
    int ret = ops.alloc(ops.data, 4096, &bo);
    CHECK(ret < 0 && ret != -EIO);
    CHECK(reports == 2 && reported[0] == -EIO && reported[1] == ret);
    CHECK(creates == 1 && closes == 1);
    close(ws.fd);

    /* A successful mapping is freed even when GEM close fails. */
    ws.fd = open("/dev/zero", O_RDWR | O_CLOEXEC);
    CHECK(ws.fd >= 0);
    close_error = 0;
    reports = 0;
    CHECK(!ops.alloc(ops.data, 4096, &bo));
    CHECK(bo.handle == 17 && bo.gpu_va == 0x10000 && bo.map && bo.size == 4096);
    close_error = EBADF;
    ops.free(ops.data, &bo);
    CHECK(reports == 1 && reported[0] == -EBADF && creates == 2 && closes == 2);
    close(ws.fd);

    /* A render's tiled pin given up on a held depth, which keeps the reference. */
    {
        struct poulsback_ws_depth held = {
            .ws = &ws, .refs = 1, .pins = 1, .held = true, .error = -EIO};
        struct poulsback_ws_render r = {.ws = &ws, .tiled_pin = &held};
        render_pin(&r, NULL);
        CHECK(!r.tiled_pin && !held.pins && held.refs == 1);
    }
    CHECK(!pthread_mutex_destroy(&ws.lock));
    printf("poulsback-image-buffers: %u checks\n", checks);
    return 0;
}

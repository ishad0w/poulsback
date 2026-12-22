// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A typed framebuffer on CPU stand-ins (framebuffer-mocks): it is created only over a
 * SCANOUT BO whose command is one LINEAR X/ARGB8888 plane at offset 0 with every row in
 * the BO and no flag but DRM_MODE_FB_MODIFIERS (all modifiers LINEAR), or a YUV command
 * (NV12, I420, YV12, YUYV, UYVY) over any CPU_WC BO with every plane in that BO at 64-byte
 * offsets and pitches no wider than 8192 and even sizes, and holds its own GEM reference
 * with every plane naming the BO; the final put frees it at once when no image is mapped, else queues the
 * image's retirement, which polls a busy image for a bounded time, keeps a failed one, and
 * frees the framebuffer once retired; the legacy check refuses a typed framebuffer or a
 * poulsback BO's on either side; the cursor copy reads a typed framebuffer's rows at its
 * pitch into packed rows, refuses any other framebuffer and passes the BO read's error on.
 * A YUV command over gma500's own object that is not stolen memory (a dumb buffer) is
 * admitted by the same layout rules and pins the object for the framebuffer's life:
 * the final put queues the unpin on the display workqueue with a display user, and a
 * refused pin or registration leaves the object unpinned; X/ARGB8888 over it is refused.
 * The BO kind, its read and the retirement result are this suite's own stand-ins. */
#include <stdio.h>
#include <string.h>

/* Logged error sites and quiet refusals of client input, counted apart (both are the bare
 * errno outside the kernel). */
static unsigned errsite_hits, refuse_hits;
#include "../../kernel/debug/poulsback_errsite.h"
#undef POULSBACK_ERRSITE
#undef POULSBACK_REFUSE
#define POULSBACK_ERRSITE(err) (errsite_hits++, (err))
#define POULSBACK_REFUSE(err) (refuse_hits++, (err))
#include "../../kernel/display/poulsback_framebuffer.c"

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "framebuffer check %u line %d: %s\n", checks, __LINE__, #x);           \
        }                                                                                          \
    } while (0)

bool poulsback_bo_is_scanout(const struct drm_gem_object *obj)
{
    return obj->scanout;
}
bool poulsback_bo_is_object(const struct drm_gem_object *obj)
{
    return obj->poulsback;
}
bool poulsback_bo_is_display_source(const struct drm_gem_object *obj)
{
    return obj->poulsback && obj->wc;
}
/* poulsback_bo_read over BO_BYTES (a BO of bo_bytes_size): the bounds the real read
 * refuses, every call's offset recorded; bo_read_fail refuses the call that many from now. */
static unsigned char bo_bytes[384 * 64];
static size_t bo_bytes_size = sizeof(bo_bytes);
static u64 bo_read_offsets[64];
static unsigned bo_reads, bo_read_fail;
int poulsback_bo_read(struct drm_gem_object *obj, u64 offset, void *dst, size_t len)
{
    (void)obj;
    if ((bo_read_fail && !--bo_read_fail) || offset > bo_bytes_size || len > bo_bytes_size - offset)
        return -EINVAL;
    if (bo_reads < 64)
        bo_read_offsets[bo_reads] = offset;
    bo_reads++;
    memcpy(dst, bo_bytes + offset, len);
    return 0;
}
/* Retirement answers -EAGAIN while retire_busy lasts, then retire_result. */
static int retire_busy, retire_result, retire_calls;
int poulsback_display_psb_retire(struct poulsback_display_image *image)
{
    (void)image;
    retire_calls++;
    if (retire_busy) {
        retire_busy--;
        return -EAGAIN;
    }
    return retire_result;
}

static struct workqueue_struct wq;
static struct drm_psb_private psb = {.poulsback_display_wq = &wq};
static struct drm_device *const dev = &psb.dev;
static struct poulsback_display_window window;
/* The suite's object: a poulsback BO by its flags, else gma500's (bo_gem). */
static struct psb_gem_object bo_gem;
#define bo (bo_gem.base)

/* created, destroyed, retire queued, freed, held */
static bool counts_are(u32 created, u32 destroyed, u32 queued, u32 freed, u32 held)
{
    u32 c[5];
    poulsback_framebuffer_counts(c);
    return c[0] == created && c[1] == destroyed && c[2] == queued && c[3] == freed && c[4] == held;
}

/* 64x8 XRGB8888 rows of 256 bytes, inside the suite's 2,560-byte BO. */
static struct drm_mode_fb_cmd2 command(void)
{
    return (struct drm_mode_fb_cmd2){.width = 64,
                                     .height = 8,
                                     .pixel_format = DRM_FORMAT_XRGB8888,
                                     .handles = {1},
                                     .pitches = {256}};
}

/* Refused with -EINVAL at one error site, nothing allocated or kept. */
static void refused(const struct drm_mode_fb_cmd2 *cmd, int line)
{
    const unsigned sites = errsite_hits + refuse_hits;
    struct drm_framebuffer *fb = poulsback_framebuffer_create(dev, &bo, cmd);
    if (PTR_ERR(fb) != -EINVAL || mock_allocs || bo.refs != 1 || mock_fb_inits ||
        errsite_hits + refuse_hits != sites + 1)
        fprintf(stderr, "framebuffer: command from line %d not refused cleanly\n", line);
    CHECK(PTR_ERR(fb) == -EINVAL && !mock_allocs && bo.refs == 1 && !mock_fb_inits &&
          errsite_hits + refuse_hits == sites + 1);
}

/* A refusal of the BO's kind (the client's choice): a counted refusal, not a logged site. */
static void kind_refused(const struct drm_mode_fb_cmd2 *cmd, int line)
{
    const unsigned refusals = refuse_hits;
    refused(cmd, line);
    CHECK(refuse_hits == refusals + 1);
}

static void test_command_rules(void)
{
    struct drm_mode_fb_cmd2 c;
    unsigned i;
    bo = (struct drm_gem_object){.size = 256 * 10, .refs = 1, .scanout = true, .poulsback = true};
    bo.scanout = false;
    c = command();
    refused(&c, __LINE__);
    bo.scanout = true;
    c = command(), c.flags = DRM_MODE_FB_INTERLACED;
    refused(&c, __LINE__);
    c = command(), c.flags = DRM_MODE_FB_INTERLACED | DRM_MODE_FB_MODIFIERS;
    refused(&c, __LINE__);
    c = command(), c.pixel_format = DRM_FORMAT_RGB565;
    refused(&c, __LINE__);
    /* The view: a pitch of 64-byte steps holding a row, every row inside the BO. */
    c = command(), c.pitches[0] = 320 - 32;
    refused(&c, __LINE__);
    c = command(), c.pitches[0] = 192;
    refused(&c, __LINE__);
    c = command(), c.height = 11;
    refused(&c, __LINE__);
    c = command(), c.width = 0;
    refused(&c, __LINE__);
    /* One plane at offset 0 with no modifier: any other plane field refuses. */
    for (i = 0; i < 4; i++) {
        c = command(), c.offsets[i] = 64;
        refused(&c, __LINE__);
        c = command(), c.modifier[i] = 1;
        refused(&c, __LINE__);
        c = command(), c.flags = DRM_MODE_FB_MODIFIERS, c.modifier[i] = 1;
        refused(&c, __LINE__);
        if (i) {
            c = command(), c.handles[i] = 1;
            refused(&c, __LINE__);
            c = command(), c.pitches[i] = 256;
            refused(&c, __LINE__);
        }
    }
    CHECK(counts_are(0, 0, 0, 0, 0));
}

/* 64x8 NV12 at pitch 64: luma at 0, the half-height chroma plane at 1024. */
static struct drm_mode_fb_cmd2 yuv_command(u32 format)
{
    struct drm_mode_fb_cmd2 c = {.width = 64, .height = 8, .pixel_format = format};
    c.handles[0] = 1, c.pitches[0] = 64;
    if (format == DRM_FORMAT_YUYV || format == DRM_FORMAT_UYVY)
        c.pitches[0] = 128;
    if (format == DRM_FORMAT_NV12)
        c.handles[1] = 1, c.pitches[1] = 64, c.offsets[1] = 1024;
    if (format == DRM_FORMAT_YUV420 || format == DRM_FORMAT_YVU420) {
        c.handles[1] = c.handles[2] = 1;
        c.pitches[1] = c.pitches[2] = 64;
        c.offsets[1] = 1024, c.offsets[2] = 1536;
    }
    return c;
}

static void accepted(const struct drm_mode_fb_cmd2 *cmd, u32 planes, int line)
{
    struct drm_framebuffer *fb = poulsback_framebuffer_create(dev, &bo, cmd);
    u32 i;
    bool ok = !IS_ERR(fb) && bo.refs == 2;
    for (i = 0; ok && i < 4; i++)
        ok = fb->obj[i] == (i < planes ? &bo : NULL);
    if (!ok)
        fprintf(stderr, "framebuffer: command from line %d not accepted\n", line);
    CHECK(ok);
    if (!IS_ERR(fb))
        fb->funcs->destroy(fb);
    CHECK(bo.refs == 1 && !mock_allocs && mock_fb_inits == mock_fb_cleanups);
    mock_fb_inits = mock_fb_cleanups = 0;
}

static void test_yuv_rules(void)
{
    static const u32 formats[] = {DRM_FORMAT_NV12, DRM_FORMAT_YUV420, DRM_FORMAT_YVU420,
                                  DRM_FORMAT_YUYV, DRM_FORMAT_UYVY};
    static const u32 planes[] = {2, 3, 3, 1, 1};
    struct drm_mode_fb_cmd2 c;
    unsigned f, i;
    u32 created, destroyed, queued, freed, held, base[5];
    poulsback_framebuffer_counts(base);
    created = base[0], destroyed = base[1], queued = base[2], freed = base[3], held = base[4];
    mock_fb_inits = mock_fb_cleanups = 0;
    bo = (struct drm_gem_object){.size = 2048, .refs = 1, .poulsback = true, .wc = true};
    for (f = 0; f < ARRAY_SIZE(formats); f++) {
        c = yuv_command(formats[f]);
        accepted(&c, planes[f], __LINE__);
        c.flags = DRM_MODE_FB_MODIFIERS;
        accepted(&c, planes[f], __LINE__);
        /* Not CPU_WC, or not a poulsback BO. */
        bo.wc = false;
        kind_refused(&c, __LINE__);
        bo.wc = true, bo.poulsback = false, bo_gem.stolen = true;
        kind_refused(&c, __LINE__);
        bo.poulsback = true, bo_gem.stolen = false;
        /* Odd sizes, an empty frame, a modifier, an interlaced frame. */
        c = yuv_command(formats[f]), c.width = 63;
        refused(&c, __LINE__);
        c = yuv_command(formats[f]), c.height = 7;
        refused(&c, __LINE__);
        c = yuv_command(formats[f]), c.width = 0;
        refused(&c, __LINE__);
        c = yuv_command(formats[f]), c.flags = DRM_MODE_FB_INTERLACED;
        refused(&c, __LINE__);
        for (i = 0; i < 4; i++) {
            c = yuv_command(formats[f]), c.flags = DRM_MODE_FB_MODIFIERS, c.modifier[i] = 1;
            refused(&c, __LINE__);
            if (i < planes[f]) {
                /* Another BO (handles[0] names the BO itself), a pitch or offset
                 * off the 64-byte grid, a pitch narrower than the row or wider
                 * than 8192, rows past the BO. */
                if (planes[f] > 1) {
                    c = yuv_command(formats[f]), c.handles[i] = 2;
                    refused(&c, __LINE__);
                }
                c = yuv_command(formats[f]), c.pitches[i] += 32;
                refused(&c, __LINE__);
                c = yuv_command(formats[f]), c.offsets[i] += 32;
                refused(&c, __LINE__);
                c = yuv_command(formats[f]), c.pitches[i] -= 64;
                refused(&c, __LINE__);
                c = yuv_command(formats[f]), c.pitches[i] = 8256;
                refused(&c, __LINE__);
                c = yuv_command(formats[f]), c.offsets[i] = 2048 - 64;
                refused(&c, __LINE__);
                c = yuv_command(formats[f]), c.offsets[i] = 0xffffffc0u;
                refused(&c, __LINE__);
            } else {
                /* A plane the format does not have names nothing. */
                c = yuv_command(formats[f]), c.handles[i] = 1;
                refused(&c, __LINE__);
                c = yuv_command(formats[f]), c.pitches[i] = 64;
                refused(&c, __LINE__);
                c = yuv_command(formats[f]), c.offsets[i] = 64;
                refused(&c, __LINE__);
            }
        }
    }
    /* A pitch of 8192 is the widest accepted; the last chroma row may end the BO. */
    bo.size = 8192 * 12;
    c = yuv_command(DRM_FORMAT_NV12), c.pitches[0] = c.pitches[1] = 8192;
    c.offsets[1] = 8192 * 8;
    accepted(&c, 2, __LINE__);
    c.offsets[1] += 64;
    refused(&c, __LINE__);
    /* 8256 is refused by the width rule alone: the BO holds every row. */
    bo.size = 8256 * 12;
    c = yuv_command(DRM_FORMAT_NV12), c.pitches[0] = c.pitches[1] = 8256;
    c.offsets[1] = 8256 * 8;
    refused(&c, __LINE__);
    c.pitches[0] = c.pitches[1] = 8192;
    accepted(&c, 2, __LINE__);
    /* The VA decoder's 1920x1080 surface as it is (the overlay's zero-copy path,
     * src/va/va_surface.c): one CPU_WC GENERAL BO of 3,342,336 bytes, pitch 2048, the
     * chroma plane at 2048 * align32(1080) = 2,228,224. Both the display size and the
     * coded 1920x1088, whose last chroma row ends the BO; two rows more do not fit. */
    bo.size = 3342336;
    c = (struct drm_mode_fb_cmd2){.width = 1920, .height = 1080, .pixel_format = DRM_FORMAT_NV12};
    c.handles[0] = c.handles[1] = 1;
    c.pitches[0] = c.pitches[1] = 2048;
    c.offsets[1] = 2228224;
    accepted(&c, 2, __LINE__);
    c.height = 1088;
    accepted(&c, 2, __LINE__);
    c.height = 1090;
    refused(&c, __LINE__);
    /* ARGB8888 still needs a SCANOUT BO, CPU_WC or not (XRGB8888: test_overlay_rgb). */
    bo = (struct drm_gem_object){.size = 256 * 10, .refs = 1, .poulsback = true, .wc = true};
    c = command(), c.pixel_format = DRM_FORMAT_ARGB8888;
    kind_refused(&c, __LINE__);
    CHECK(counts_are(created + 5 * 2 + 4, destroyed + 5 * 2 + 4, queued, freed + 5 * 2 + 4, held));
}

/* A dumb buffer's YUV framebuffer (IGT kms_atomic plane-overlay-legacy: NV12 640x400
 * at pitch 640, the chroma plane at 256,000 in one dumb buffer). */
static void test_gem_yuv(void)
{
    static const u32 formats[] = {DRM_FORMAT_NV12, DRM_FORMAT_YUV420, DRM_FORMAT_YVU420,
                                  DRM_FORMAT_YUYV, DRM_FORMAT_UYVY};
    struct drm_mode_fb_cmd2 c;
    struct drm_framebuffer *fb;
    unsigned f;
    u32 offset = 0, base[5];

    poulsback_framebuffer_counts(base);
    for (f = 0; f < ARRAY_SIZE(formats); f++)
        CHECK(poulsback_framebuffer_yuv(formats[f]));
    CHECK(!poulsback_framebuffer_yuv(DRM_FORMAT_XRGB8888) &&
          !poulsback_framebuffer_yuv(DRM_FORMAT_ARGB8888) &&
          !poulsback_framebuffer_yuv(DRM_FORMAT_RGB565));
    bo_gem = (struct psb_gem_object){.base = {.size = 385024, .refs = 1}, .offset = 0x00a40000};
    c = (struct drm_mode_fb_cmd2){.width = 640, .height = 400, .pixel_format = DRM_FORMAT_NV12};
    c.handles[0] = c.handles[1] = 1;
    c.pitches[0] = c.pitches[1] = 640;
    c.offsets[1] = 640 * 400;
    mock_fb_inits = mock_fb_cleanups = 0;
    fb = poulsback_framebuffer_create(dev, &bo, &c);
    CHECK(!IS_ERR(fb) && bo.refs == 2 && bo_gem.in_gart == 1 && mock_fb_inits == 1);
    if (IS_ERR(fb))
        return;
    CHECK(fb->obj[0] == &bo && fb->obj[1] == &bo && poulsback_framebuffer_is_object(fb));
    CHECK(!poulsback_framebuffer_gem_offset(fb, &offset) && offset == 0x00a40000);
    /* The final put: the unpin waits for the display workqueue, holding a user. */
    wq.queued = NULL;
    fb->funcs->destroy(fb);
    CHECK(wq.queued && wq.delay == 0 && bo_gem.in_gart == 1 && bo.refs == 2 &&
          psb.poulsback_display_users == 1 && !dev->event_lock);
    if (wq.queued)
        wq.queued->work.func(&wq.queued->work);
    CHECK(bo_gem.in_gart == 0 && bo.refs == 1 && !mock_allocs && !psb.poulsback_display_users &&
          mock_fb_cleanups == 1);
    CHECK(counts_are(base[0] + 1, base[1] + 1, base[2] + 1, base[3] + 1, base[4]));
    mock_fb_inits = mock_fb_cleanups = 0;
    /* The same layout rules: a chroma plane past the object is refused, unpinned. */
    c.offsets[1] = 385024 - 64;
    refused(&c, __LINE__);
    c.offsets[1] = 640 * 400;
    /* Stolen memory has no pages to bind; X/ARGB8888 is gma500's own framebuffer. */
    bo_gem.stolen = true;
    kind_refused(&c, __LINE__);
    bo_gem.stolen = false;
    c = command();
    kind_refused(&c, __LINE__);
    CHECK(bo_gem.in_gart == 0);
    /* A refused pin, or a refused registration after the pin: nothing kept. */
    c = (struct drm_mode_fb_cmd2){.width = 64, .height = 8, .pixel_format = DRM_FORMAT_YUYV};
    c.handles[0] = 1, c.pitches[0] = 128;
    bo_gem.pin_error = -EBUSY;
    CHECK(PTR_ERR(poulsback_framebuffer_create(dev, &bo, &c)) == -EBUSY);
    CHECK(!mock_allocs && bo.refs == 1 && bo_gem.in_gart == 0);
    mock_fb_init_error = -ENOSPC;
    CHECK(PTR_ERR(poulsback_framebuffer_create(dev, &bo, &c)) == -ENOSPC);
    mock_fb_init_error = 0;
    CHECK(!mock_allocs && bo.refs == 1 && bo_gem.in_gart == 0);
    /* A poulsback BO's framebuffer has no gma500 binding. */
    bo = (struct drm_gem_object){.size = 2048, .refs = 1, .poulsback = true, .wc = true};
    c = yuv_command(DRM_FORMAT_NV12);
    fb = poulsback_framebuffer_create(dev, &bo, &c);
    CHECK(!IS_ERR(fb) && poulsback_framebuffer_gem_offset(fb, &offset) == -ENOENT &&
          bo_gem.in_gart == 0);
    if (!IS_ERR(fb))
        fb->funcs->destroy(fb);
    CHECK(bo.refs == 1 && !mock_allocs);
    CHECK(counts_are(base[0] + 2, base[1] + 2, base[2] + 1, base[3] + 2, base[4]));
}

static void test_create_and_free(void)
{
    struct drm_mode_fb_cmd2 c = command();
    struct drm_framebuffer *fb;
    mock_alloc_fail = true;
    CHECK(PTR_ERR(poulsback_framebuffer_create(dev, &bo, &c)) == -ENOMEM && bo.refs == 1);
    mock_alloc_fail = false;
    /* A refused registration frees the framebuffer and takes no reference. */
    mock_fb_init_error = -ENOSPC;
    CHECK(PTR_ERR(poulsback_framebuffer_create(dev, &bo, &c)) == -ENOSPC);
    CHECK(!mock_allocs && bo.refs == 1);
    mock_fb_init_error = 0;
    CHECK(counts_are(0, 0, 0, 0, 0));
    /* ARGB8888 is the other accepted format; the command is the layout. */
    c.pixel_format = DRM_FORMAT_ARGB8888;
    fb = poulsback_framebuffer_create(dev, &bo, &c);
    CHECK(!IS_ERR(fb) && fb->obj[0] == &bo && bo.refs == 2 && mock_fb_inits == 1);
    CHECK(fb->dev == dev && fb->width == 64 && fb->height == 8 && fb->pitches[0] == 256);
    CHECK(poulsback_framebuffer_is_object(fb) && poulsback_framebuffer_image(fb));
    CHECK(!poulsback_framebuffer_image(fb)->window && counts_are(1, 0, 0, 0, 0));
    /* The final put of an unmapped framebuffer frees it at once. */
    fb->funcs->destroy(fb);
    CHECK(mock_fb_cleanups == 1 && bo.refs == 1 && !mock_allocs && !wq.count);
    CHECK(!psb.poulsback_display_users);
    CHECK(counts_are(1, 1, 0, 1, 0));
    /* Naming the modifiers (all LINEAR) is the same layout. */
    c = command(), c.flags = DRM_MODE_FB_MODIFIERS;
    fb = poulsback_framebuffer_create(dev, &bo, &c);
    CHECK(!IS_ERR(fb) && fb->modifier == 0 && bo.refs == 2 && counts_are(2, 1, 0, 1, 0));
    if (!IS_ERR(fb))
        fb->funcs->destroy(fb);
    CHECK(bo.refs == 1 && !mock_allocs && counts_are(2, 2, 0, 2, 0));
}

/* A mapped framebuffer whose final put queued its retirement. */
static struct delayed_work *mapped_destroyed(void)
{
    struct drm_mode_fb_cmd2 c = command();
    struct drm_framebuffer *fb = poulsback_framebuffer_create(dev, &bo, &c);
    if (IS_ERR(fb))
        return NULL;
    poulsback_framebuffer_image(fb)->window = &window;
    wq.queued = NULL;
    fb->funcs->destroy(fb);
    return wq.queued;
}

/* Runs queued work until none is queued again; returns how often it was queued again. */
static int run(struct delayed_work *work)
{
    int requeued = 0;
    for (;;) {
        wq.queued = NULL;
        work->work.func(&work->work);
        if (!wq.queued)
            return requeued;
        CHECK(wq.queued == work && wq.delay == RETIRE_POLL_MS);
        requeued++;
    }
}

static void test_retire(void)
{
    struct delayed_work *work = mapped_destroyed();
    /* Queued at once on the display workqueue; the BO stays referenced until freed,
     * and the pending retirement holds a display user (system sleep waits for it). */
    CHECK(work && wq.delay == 0 && bo.refs == 2 && mock_allocs == 1);
    CHECK(counts_are(3, 3, 1, 2, 0) && psb.poulsback_display_users == 1 && !dev->event_lock);
    /* Busy twice, then retired: polled with the user kept, then freed and dropped. */
    retire_busy = 2, retire_result = 0, retire_calls = 0;
    wq.queued = NULL;
    work->work.func(&work->work);
    CHECK(wq.queued == work && psb.poulsback_display_users == 1);
    CHECK(work && run(work) == 1 && retire_calls == 3);
    CHECK(bo.refs == 1 && !mock_allocs && counts_are(3, 3, 1, 3, 0));
    CHECK(!psb.poulsback_display_users);
    /* A failed retirement keeps the framebuffer and its reference for the boot. */
    work = mapped_destroyed();
    retire_busy = 0, retire_result = -EIO;
    CHECK(work && run(work) == 0 && mock_errors == 1);
    CHECK(bo.refs == 2 && mock_allocs == 1 && counts_are(4, 4, 2, 3, 1));
    CHECK(!psb.poulsback_display_users);
    if (work)
        framebuffer_free(container_of(work, struct poulsback_framebuffer, retire));
    /* Busy past the poll budget: held, never freed. */
    work = mapped_destroyed();
    retire_busy = 1000, retire_calls = 0;
    CHECK(work && run(work) == RETIRE_POLLS && retire_calls == RETIRE_POLLS + 1);
    CHECK(bo.refs == 2 && mock_errors == 2 && counts_are(5, 5, 3, 4, 2));
    CHECK(!psb.poulsback_display_users && !mock_put_underflows && !dev->event_lock);
    if (work)
        framebuffer_free(container_of(work, struct poulsback_framebuffer, retire));
    retire_busy = 0;
    CHECK(bo.refs == 1 && !mock_allocs);
}

static void test_legacy_check(void)
{
    static const struct drm_framebuffer_funcs other_funcs;
    struct drm_gem_object foreign_bo = {.size = 4096, .refs = 1};
    struct drm_framebuffer foreign = {.funcs = &other_funcs, .obj = {&foreign_bo}};
    struct drm_framebuffer empty = {.funcs = &other_funcs};
    struct drm_framebuffer ours_bo = {.funcs = &other_funcs, .obj = {&bo}};
    struct drm_mode_fb_cmd2 c = command();
    struct drm_framebuffer *typed = poulsback_framebuffer_create(dev, &bo, &c);
    CHECK(!poulsback_framebuffer_is_object(NULL) && !poulsback_framebuffer_is_object(&foreign));
    CHECK(!poulsback_framebuffer_image(&foreign));
    CHECK(poulsback_framebuffer_legacy_check(NULL, NULL) == 0);
    CHECK(poulsback_framebuffer_legacy_check(&foreign, NULL) == 0);
    CHECK(poulsback_framebuffer_legacy_check(&foreign, &foreign) == 0);
    /* Either side refuses: typed, without a GEM object, or a poulsback BO's. */
    CHECK(poulsback_framebuffer_legacy_check(typed, &foreign) == -EOPNOTSUPP);
    CHECK(poulsback_framebuffer_legacy_check(&foreign, typed) == -EOPNOTSUPP);
    CHECK(poulsback_framebuffer_legacy_check(&empty, NULL) == -EINVAL);
    CHECK(poulsback_framebuffer_legacy_check(NULL, &empty) == -EINVAL);
    CHECK(poulsback_framebuffer_legacy_check(&ours_bo, &foreign) == -EOPNOTSUPP);
    CHECK(poulsback_framebuffer_legacy_check(&foreign, &ours_bo) == -EOPNOTSUPP);
    if (!IS_ERR(typed))
        typed->funcs->destroy(typed);
    CHECK(bo.refs == 1 && !mock_allocs);
}

/* A 64x64 ARGB cursor at pitch 384 (rows 64 bytes apart beyond the packed 256): each row is
 * read at y * 384 (row 21 at 8064, across the BO's first page end, is one read), the image
 * lands packed; a framebuffer that is not typed and a failed read are refused. */
static void test_cursor_copy(void)
{
    static const struct drm_framebuffer_funcs other_funcs;
    static unsigned char dst[64 * 256];
    struct drm_gem_object cursor_bo = {
        .size = sizeof(bo_bytes), .refs = 1, .scanout = true, .poulsback = true};
    struct drm_mode_fb_cmd2 c = {.width = 64,
                                 .height = 64,
                                 .pixel_format = DRM_FORMAT_ARGB8888,
                                 .handles = {1},
                                 .pitches = {384}};
    struct drm_framebuffer foreign = {.funcs = &other_funcs, .width = 64, .height = 64};
    struct drm_framebuffer *fb = poulsback_framebuffer_create(dev, &cursor_bo, &c);
    unsigned i, y, same = 1;
    for (i = 0; i < sizeof(bo_bytes); i++)
        bo_bytes[i] = (unsigned char)(i * 7 + i / 256);
    CHECK(!IS_ERR(fb));
    if (IS_ERR(fb))
        return;
    CHECK(poulsback_framebuffer_cursor_copy(&foreign, dst) == -EINVAL && !bo_reads);
    CHECK(poulsback_framebuffer_cursor_copy(fb, dst) == 0 && bo_reads == 64);
    for (y = 0; y < 64; y++)
        same &= bo_read_offsets[y] == (u64)y * 384 &&
                !memcmp(dst + y * 256, bo_bytes + (size_t)y * 384, 256);
    CHECK(same && bo_read_offsets[21] == 8064); /* bytes 8064..8319: pages 1 and 2 */
    bo_reads = 0;
    bo_read_fail = 22;
    CHECK(poulsback_framebuffer_cursor_copy(fb, dst) == -EINVAL && bo_reads == 21);
    bo_read_fail = 0;
    fb->funcs->destroy(fb);
    CHECK(cursor_bo.refs == 1 && !mock_allocs);
}

/* XRGB8888 over a CPU_WC BO (a Wayland EGL window's back buffer, the overlay's
 * alone): the SCANOUT view rules; ARGB8888 there, XRGB8888 over a BO that is
 * neither SCANOUT nor CPU_WC and a gma500 object are refused. Only a SCANOUT
 * one is the primary's (poulsback_framebuffer_scanout). */
static void test_overlay_rgb(void)
{
    struct drm_mode_fb_cmd2 c;
    struct drm_framebuffer *fb;
    bo = (struct drm_gem_object){.size = 256 * 10, .refs = 1, .poulsback = true, .wc = true};
    c = command();
    accepted(&c, 1, __LINE__);
    c = command(), c.pixel_format = DRM_FORMAT_ARGB8888;
    kind_refused(&c, __LINE__);
    c = command(), c.pitches[0] = 192;
    refused(&c, __LINE__);
    c = command(), c.offsets[0] = 64;
    refused(&c, __LINE__);
    c = command(), c.height = 11;
    refused(&c, __LINE__);
    bo.wc = false;
    c = command();
    kind_refused(&c, __LINE__);
    bo.wc = true, bo.poulsback = false;
    kind_refused(&c, __LINE__);
    bo.poulsback = true;
    fb = poulsback_framebuffer_create(dev, &bo, &c);
    CHECK(!IS_ERR(fb) && poulsback_framebuffer_is_object(fb) && !poulsback_framebuffer_scanout(fb));
    if (!IS_ERR(fb))
        fb->funcs->destroy(fb);
    bo.wc = false, bo.scanout = true;
    fb = poulsback_framebuffer_create(dev, &bo, &c);
    CHECK(!IS_ERR(fb) && poulsback_framebuffer_scanout(fb));
    if (!IS_ERR(fb))
        fb->funcs->destroy(fb);
    CHECK(!poulsback_framebuffer_scanout(NULL) && bo.refs == 1 && !mock_allocs);
    mock_fb_inits = mock_fb_cleanups = 0;
}

int main(void)
{
    test_command_rules();
    test_create_and_free();
    test_retire();
    test_legacy_check();
    test_cursor_copy();
    test_yuv_rules();
    test_gem_yuv();
    test_overlay_rgb();
    printf("framebuffer: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}

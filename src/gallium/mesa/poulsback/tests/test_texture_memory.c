// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The kind of memory of a texture's storage and copies, through a real GL context of the locked
 * Mesa on the product's screen, over the capability table's kernel (test_captable_kernel.c).
 *
 * The first POT shadow or apron copy of a texture is write-combined. Once the texels change after a
 * draw, in a part or as a whole, while its job runs, after it or in its frame, the texture's copies
 * are write-back. Storage that the chip reads or writes itself (a mip chain's) is write-back as
 * made and moves to write-combined memory in the second picture that draws it, within what a
 * picture may move, or when it is bound as a target, unless a job or a transfer writes it, memory
 * is refused, it is small, or the CPU has read it or changed it after a draw. The first change, or
 * the CPU's first read, brings it back for good. Storage of over 1 MiB takes a write where it is.
 *
 * So the CPU's own accesses read write-combined storage once at most, the driver's copies into a
 * shared BO and out of it once each, each draw samples the texels of its time,
 * what a job draws and what another context uploads meanwhile both arrive in the texture (a volume
 * with an open slice may refuse the upload), and nothing that nothing reads stays in memory. A copy or a move that the kernel has no memory for
 * leaves the draw to the texture's own bytes.
 *
 * usage: poulsback-texture-memory */
#include "test_captable.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_context_private.h"
#include "poulsback_public.h"
#include "sgx535_texture_layout.h"
#include "pipe/p_context.h"
#include "pipe/p_screen.h"
#include "main/texobj.h"
#include "util/u_math.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: %s: CHECK failed: %s\n", __FILE__, __LINE__, title, #x);       \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)
static const char *title = "setup";
#include "test_gl_context.h"

/* The CPU's accesses that read write-combined storage. One for writes alone gets memory of UNREAD
 * bytes, so that a read of it shows in the texels; its end stores the bytes that are others. No
 * texel here has an UNREAD byte. */
enum { UNREAD = 0xa7 };
static unsigned slow_reads;
static struct {
    struct poulsback_ws_image *image;
    uint8_t *to, *bytes;
    uint64_t size;
} written[4];
int __real_poulsback_ws_image_cpu_begin(struct poulsback_ws_image *, enum poulsback_ws_cpu_access,
                                        void **, uint64_t *);
int __wrap_poulsback_ws_image_cpu_begin(struct poulsback_ws_image *, enum poulsback_ws_cpu_access,
                                        void **, uint64_t *);
void __real_poulsback_ws_image_cpu_end(struct poulsback_ws_image *);
void __wrap_poulsback_ws_image_cpu_end(struct poulsback_ws_image *);
int __wrap_poulsback_ws_image_cpu_begin(struct poulsback_ws_image *image,
                                        enum poulsback_ws_cpu_access access, void **address,
                                        uint64_t *size)
{
    const int ret = __real_poulsback_ws_image_cpu_begin(image, access, address, size);
    if (ret || !poulsback_ws_image_write_combined(image))
        return ret;
    if (access & POULSBACK_WS_CPU_READ) {
        slow_reads++;
        return 0;
    }
    unsigned i = 0;
    while (written[i].image)
        CHECK(++i < ARRAY_SIZE(written));
    written[i].image = image, written[i].to = *address, written[i].size = *size;
    written[i].bytes = malloc(*size);
    CHECK(written[i].bytes);
    *address = memset(written[i].bytes, UNREAD, *size);
    return 0;
}
void __wrap_poulsback_ws_image_cpu_end(struct poulsback_ws_image *image)
{
    for (unsigned i = 0; i < ARRAY_SIZE(written); i++) {
        if (written[i].image != image)
            continue;
        for (uint64_t at = 0; at < written[i].size; at++)
            if (written[i].bytes[at] != UNREAD)
                written[i].to[at] = written[i].bytes[at];
        free(written[i].bytes);
        written[i].image = NULL;
    }
    __real_poulsback_ws_image_cpu_end(image);
}

enum { TARGET = 64, SIDE = 128 };
static struct poulsback_context *context;
static struct gl_context *gl;

/* The chip's writes into TARGET, each byte DRAWN, by the next job for it. Until that job is
 * submitted the context OTHER reads the texture and tries to give it other storage, wherever its
 * thread could. With UPLOAD the job keeps the bytes that it loads as UPLOADED, and OTHER writes those
 * into a part of TARGET as soon as the storage that the job loads from is chosen. BUSY: an earlier
 * job for it still runs. */
enum { DRAWN = 0x5c, UPLOADED = 0x77, PART_AT = 40, PART = 8, PART_LAYER = 2 };
static struct {
    struct pipe_resource *target;
    struct pipe_context *other;
    bool upload, uploaded, busy;
    uint32_t loaded; /* the handle of that storage */
    unsigned jobs;
} chip;
bool __real_poulsback_ws_image_gpu_busy(struct poulsback_ws_image *);
bool __wrap_poulsback_ws_image_gpu_busy(struct poulsback_ws_image *);
bool __wrap_poulsback_ws_image_gpu_busy(struct poulsback_ws_image *image)
{
    return chip.busy || __real_poulsback_ws_image_gpu_busy(image);
}
/* P writes UPLOADED into the part of R; false when R takes no upload now. */
static bool uploads(struct pipe_context *p, struct pipe_resource *r)
{
    const struct pipe_box box = {.x = PART_AT,
                                 .y = PART_AT,
                                 .z = r->target == PIPE_TEXTURE_3D ? PART_LAYER : 0,
                                 .width = PART,
                                 .height = PART,
                                 .depth = 1};
    struct pipe_transfer *transfer;
    uint8_t *to = p->texture_map(p, r, 0, PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE, &box, &transfer);
    if (!to)
        return false;
    for (unsigned y = 0; y < PART; y++)
        memset(to + y * transfer->stride, UPLOADED, PART * 4);
    p->texture_unmap(p, transfer);
    return true;
}
static void load_chosen(struct pipe_resource *r, uint32_t handle)
{
    if (r != chip.target || !chip.upload || chip.loaded)
        return;
    chip.loaded = handle;
    if (chip.other)
        chip.uploaded = uploads(chip.other, r);
}
int __real_poulsback_context_target_texture_capture(struct poulsback_context *,
                                                    struct poulsback_fragment_texture *,
                                                    const char **,
                                                    struct poulsback_texture_capture *);
int __wrap_poulsback_context_target_texture_capture(struct poulsback_context *,
                                                    struct poulsback_fragment_texture *,
                                                    const char **,
                                                    struct poulsback_texture_capture *);
int __wrap_poulsback_context_target_texture_capture(struct poulsback_context *c,
                                                    struct poulsback_fragment_texture *t,
                                                    const char **refusal,
                                                    struct poulsback_texture_capture *capture)
{
    const int e = __real_poulsback_context_target_texture_capture(c, t, refusal, capture);
    load_chosen(c->scene_target, t->handle);
    return e;
}
int __real_poulsback_context_slice_texture(struct pipe_resource *, unsigned,
                                           struct poulsback_fragment_texture *,
                                           struct poulsback_texture_capture *, const char **);
int __wrap_poulsback_context_slice_texture(struct pipe_resource *, unsigned,
                                           struct poulsback_fragment_texture *,
                                           struct poulsback_texture_capture *, const char **);
int __wrap_poulsback_context_slice_texture(struct pipe_resource *r, unsigned level,
                                           struct poulsback_fragment_texture *t,
                                           struct poulsback_texture_capture *capture,
                                           const char **refusal)
{
    const int e = __real_poulsback_context_slice_texture(r, level, t, capture, refusal);
    load_chosen(r, t->handle);
    return e;
}
static void other_context(void)
{
    struct poulsback_texture_moves moves = {.picture = UINT32_MAX};
    const struct pipe_box box = {.width = 1, .height = 1, .depth = 1};
    struct pipe_transfer *transfer;
    uint64_t charged;
    if (!chip.target || !chip.other)
        return;
    (void)poulsback_resource_texture_move(chip.target, &moves, true);
    if (chip.other->texture_map(chip.other, chip.target, 0, PIPE_MAP_READ, &box, &transfer))
        chip.other->texture_unmap(chip.other, transfer);
    (void)poulsback_resource_texture_rename(chip.target, UINT64_MAX, false, &charged);
}
static void chip_writes(struct poulsback_ws_image *image, uint64_t offset, uint64_t bytes)
{
    void *to;
    uint64_t size;
    if (!chip.target)
        return;
    CHECK(!__real_poulsback_ws_image_cpu_begin(image, POULSBACK_WS_CPU_WRITE, &to, &size));
    bytes = MIN2(bytes, size - offset);
    if (chip.upload) {
        uint8_t *from = malloc((size_t)size);
        CHECK(from && chip.loaded);
        (void)captable_bo(chip.loaded, from, (size_t)size);
        for (uint64_t i = offset; i < offset + bytes; i++)
            ((uint8_t *)to)[i] = from[i] == UPLOADED ? UPLOADED : DRAWN;
        free(from);
    } else {
        memset((uint8_t *)to + offset, DRAWN, (size_t)bytes);
    }
    __real_poulsback_ws_image_cpu_end(image);
    chip.target = NULL;
    chip.jobs++;
}
int __real_poulsback_ws_render_submit_engine(struct poulsback_ws_render *,
                                             struct poulsback_ws_image *,
                                             const struct poulsback_ws_target *,
                                             struct poulsback_ws_depth *, bool,
                                             struct pipe_fence_handle **, uint64_t *,
                                             enum poulsback_publication *, bool *);
int __wrap_poulsback_ws_render_submit_engine(struct poulsback_ws_render *,
                                             struct poulsback_ws_image *,
                                             const struct poulsback_ws_target *,
                                             struct poulsback_ws_depth *, bool,
                                             struct pipe_fence_handle **, uint64_t *,
                                             enum poulsback_publication *, bool *);
int __wrap_poulsback_ws_render_submit_engine(struct poulsback_ws_render *render,
                                             struct poulsback_ws_image *target,
                                             const struct poulsback_ws_target *place,
                                             struct poulsback_ws_depth *depth, bool split,
                                             struct pipe_fence_handle **completion, uint64_t *id,
                                             enum poulsback_publication *publication,
                                             bool *rejected)
{
    other_context();
    if (!chip.target || chip.target->target != PIPE_TEXTURE_3D) /* a slice's resolve writes it */
        chip_writes(target, place->offset, place->span ? place->span : UINT64_MAX);
    return __real_poulsback_ws_render_submit_engine(render, target, place, depth, split, completion,
                                                    id, publication, rejected);
}
int __real_poulsback_ws_render_copy(struct poulsback_ws_render *, struct poulsback_ws_image *,
                                    struct poulsback_ws_image *,
                                    const struct poulsback_engine_copy *,
                                    struct pipe_fence_handle **, enum poulsback_publication *);
int __wrap_poulsback_ws_render_copy(struct poulsback_ws_render *, struct poulsback_ws_image *,
                                    struct poulsback_ws_image *,
                                    const struct poulsback_engine_copy *,
                                    struct pipe_fence_handle **, enum poulsback_publication *);
int __wrap_poulsback_ws_render_copy(struct poulsback_ws_render *render,
                                    struct poulsback_ws_image *dst, struct poulsback_ws_image *src,
                                    const struct poulsback_engine_copy *copy,
                                    struct pipe_fence_handle **completion,
                                    enum poulsback_publication *publication)
{
    other_context();
    chip_writes(dst, 0, UINT64_MAX);
    return __real_poulsback_ws_render_copy(render, dst, src, copy, completion, publication);
}
int __real_poulsback_ws_render_publication_prepare(struct poulsback_ws_render *, bool);
int __wrap_poulsback_ws_render_publication_prepare(struct poulsback_ws_render *, bool);
int __wrap_poulsback_ws_render_publication_prepare(struct poulsback_ws_render *render, bool split)
{
    other_context(); /* a slice does not own its volume yet */
    return __real_poulsback_ws_render_publication_prepare(render, split);
}
int __real_poulsback_ws_render_copy_views(struct poulsback_ws_render *, struct poulsback_ws_image *,
                                          const struct poulsback_ws_copy_view *,
                                          struct poulsback_ws_image *,
                                          const struct poulsback_ws_copy_view *,
                                          struct pipe_fence_handle **,
                                          enum poulsback_publication *);
int __wrap_poulsback_ws_render_copy_views(struct poulsback_ws_render *, struct poulsback_ws_image *,
                                          const struct poulsback_ws_copy_view *,
                                          struct poulsback_ws_image *,
                                          const struct poulsback_ws_copy_view *,
                                          struct pipe_fence_handle **,
                                          enum poulsback_publication *);
int __wrap_poulsback_ws_render_copy_views(struct poulsback_ws_render *render,
                                          struct poulsback_ws_image *dst,
                                          const struct poulsback_ws_copy_view *dst_view,
                                          struct poulsback_ws_image *src,
                                          const struct poulsback_ws_copy_view *src_view,
                                          struct pipe_fence_handle **completion,
                                          enum poulsback_publication *publication)
{
    other_context();
    chip_writes(dst, dst_view->offset, dst_view->span);
    return __real_poulsback_ws_render_copy_views(render, dst, dst_view, src, src_view, completion,
                                                 publication);
}

/* What the chip reads of the texture under REPEAT: its copy, or its own storage. */
enum reads { COPY, OWN };
/* A 2D texture of WIDTH x HEIGHT with its texels as the program last gave them, in LAST more levels
 * each byte the level's number. */
struct texture {
    GLuint name;
    unsigned width, height, last;
    struct pipe_resource *resource;
    uint32_t texels[SIDE * SIDE];
};
/* New texels for the box, which the bound texture gets. */
static void load(struct texture *t, unsigned x, unsigned y, unsigned width, unsigned height)
{
    static uint32_t seed, box[SIDE * SIDE];
    seed++;
    for (unsigned i = 0; i < width * height; i++) {
        uint8_t texel[4];
        box[i] = (i * 2654435761u + seed * 40503u) ^ seed << 24;
        memcpy(texel, &box[i], 4);
        for (unsigned k = 0; k < 4; k++)
            texel[k] ^= texel[k] == UNREAD;
        memcpy(&box[i], texel, 4);
        t->texels[(y + i / width) * t->width + x + i % width] = box[i];
    }
    GL(TexSubImage2D)(GL_TEXTURE_2D, 0, (GLint)x, (GLint)y, (GLsizei)width, (GLsizei)height,
                      GL_BGRA, GL_UNSIGNED_BYTE, box);
}
static void part(struct texture *t)
{
    load(t, 9, 7, 20, 12);
}
/* The bound texture as levels of FORMAT, each byte the level's number; returns its resource. */
static struct pipe_resource *levels_new(GLuint *name, GLenum format, unsigned width,
                                        unsigned height, unsigned last)
{
    uint8_t *texels = malloc((size_t)width * height * 4);
    CHECK(texels);
    GL(GenTextures)(1, name);
    GL(BindTexture)(GL_TEXTURE_2D, *name);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                      last ? GL_LINEAR_MIPMAP_NEAREST : GL_LINEAR);
    for (unsigned level = 0; level <= last; level++) {
        memset(texels, (int)level, (size_t)width * height * 4);
        GL(TexImage2D)(GL_TEXTURE_2D, (GLint)level, (GLint)format, (GLsizei)u_minify(width, level),
                       (GLsizei)u_minify(height, level), 0, GL_BGRA, GL_UNSIGNED_BYTE, texels);
    }
    free(texels);
    struct pipe_resource *r = _mesa_lookup_texture(gl, *name)->pt;
    CHECK(GL(GetError)() == GL_NO_ERROR && r && r->last_level == last);
    return r;
}
static void texture_new(struct texture *t, unsigned width, unsigned height, enum reads reads)
{
    t->width = width, t->height = height;
    t->last = reads == OWN ? util_logbase2(MAX2(width, height)) : 0;
    t->resource = levels_new(&t->name, GL_RGBA8, width, height, t->last);
    CHECK(t->resource->format == PIPE_FORMAT_B8G8R8A8_UNORM);
    load(t, 0, 0, width, height);
}
static void picture_ends(void)
{
    context->base.flush(&context->base, NULL, PIPE_FLUSH_END_OF_FRAME);
}
/* The end of a case that has the CPU read write-combined storage READS times. */
static void case_ends(const GLuint *names, unsigned count, unsigned reads)
{
    CHECK(slow_reads == reads && GL(GetError)() == GL_NO_ERROR && !written[0].image);
    slow_reads = 0;
    GL(DeleteTextures)((GLsizei)count, names);
    GL(Finish)();
    picture_ends();
    printf("ok: %s\n", title);
}
/* A draw under REPEAT past the texture's edge, captured but not yet submitted. */
static void draw(void)
{
    const unsigned skipped = context->skipped;
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
    (void)ctx(&context->base);
    CHECK(context->skipped == skipped);
}
static void jobs(unsigned count)
{
    while (count--) {
        draw();
        GL(Flush)();
    }
}
static bool handle_combined(uint32_t handle)
{
    uint8_t first;
    return captable_bo(handle, &first, 1) & POULSBACK_BO_CPU_WC;
}
/* The kind of memory of R's own storage, and of the copy that the last draw samples. */
static bool own_combined(struct pipe_resource *r)
{
    struct poulsback_ws_image *image;
    struct poulsback_ws_storage_info storage;
    CHECK(!poulsback_resource_image_acquire(r, &image) &&
          !poulsback_ws_image_storage_info(image, &storage) && !poulsback_ws_image_unref(image));
    return handle_combined(storage.handle);
}
static bool copy_combined(void)
{
    const struct poulsback_texture_unit *unit = &context->texture_unit[0];
    CHECK(unit->resource && unit->kept.shadow);
    return handle_combined(unit->kept.t.handle);
}
/* The storage that the last draw samples: its copy (or the rows, without one) holds T's texels, and
 * so does the storage of a draw before a later load. */
struct sampled {
    uint32_t handle, bytes, words[(SIDE + 32) * SIDE * 2];
    bool copy, combined;
};
static void sample(const struct texture *t, struct sampled *s)
{
    const struct poulsback_texture_unit *unit = &context->texture_unit[0];
    struct sgx535_texture_layout l;
    static uint32_t texels[SIDE * SIDE * 2], got[ARRAY_SIZE(s->words)];
    const unsigned w = t->width, h = t->height;
    const bool pot = !(w & (w - 1)) && !(h & (h - 1));
    CHECK(unit->resource == t->resource);
    s->handle = unit->kept.t.handle, s->copy = unit->kept.shadow;
    const unsigned border = s->copy && !pot;
    CHECK(sgx535_texture_layout_init(&l, SGX535_TEXTURE_2D, SGX535_TEXEL_B8G8R8A8_UNORM,
                                     w + 2 * border, h + 2 * border, 1, t->last,
                                     !t->last && (!s->copy || border)) == SGX535_TEXTURE_OK);
    s->bytes = l.size;
    CHECK(l.size <= sizeof(s->words) && l.width * l.height <= ARRAY_SIZE(texels));
    for (unsigned y = 0; y < l.height; y++)
        for (unsigned x = 0; x < l.width; x++)
            texels[y * l.width + x] = t->texels[(y + h - border) % h * w + (x + w - border) % w];
    memset(s->words, 0, l.size);
    for (unsigned level = 0; level <= t->last; level++) {
        const struct sgx535_texture_box whole = {
            0, 0, 0, u_minify(l.width, level), u_minify(l.height, level), 1};
        if (level)
            memset(texels, (int)level, sizeof(texels));
        CHECK(sgx535_texture_upload(&l, s->words, level, &whole, l.format, texels, whole.width * 4,
                                    0) == SGX535_TEXTURE_OK);
    }
    s->combined = captable_bo(s->handle, got, l.size) & POULSBACK_BO_CPU_WC;
    CHECK(!memcmp(got, s->words, l.size));
}
static void drawn(const struct texture *t, enum reads reads, bool combined, struct sampled *s)
{
    draw();
    sample(t, s);
    CHECK(s->copy == (reads == COPY) && s->combined == combined);
}
/* T's storage moves in the second picture that draws it. */
static void moved(const struct texture *t)
{
    static struct sampled s;
    drawn(t, OWN, false, &s);
    picture_ends();
    drawn(t, OWN, true, &s);
}
/* A reference to the storage HANDLE that the open frame samples. */
static struct poulsback_ws_image *frame_storage(uint32_t handle)
{
    for (uint32_t i = 0; i < context->frame_texture_count; i++) {
        struct poulsback_ws_storage_info storage;
        struct poulsback_ws_image *image = context->frame_image[i];
        if (image && !poulsback_ws_image_storage_info(image, &storage) &&
            storage.handle == handle && !poulsback_ws_image_ref(image))
            return image;
    }
    return NULL;
}

/* When the texels change: the draw before is in the open frame, its job runs or it has ended. */
enum when { IN_FRAME, JOB_RUNS, JOB_ENDED, TIMES };
static void draw_ends(enum when when)
{
    captable_jobs_run(when == JOB_RUNS);
    if (when == JOB_RUNS)
        GL(Flush)();
    else if (when == JOB_ENDED)
        GL(Finish)();
}
/* Three loads after draws, of a part or of every texel. */
static void changes(unsigned width, unsigned height, enum reads reads, enum when when, bool whole)
{
    static struct texture t;
    static struct sampled before, after;
    texture_new(&t, width, height, reads);
    if (reads == OWN)
        moved(&t);
    drawn(&t, reads, true, &before);
    drawn(&t, reads, true, &after);
    CHECK(after.handle == before.handle && own_combined(t.resource) == (reads == OWN));
    GL(Finish)();
    const uint64_t bytes = captable_bytes();
    for (unsigned change = 0; change < 3; change++) {
        static uint32_t held[ARRAY_SIZE(before.words)];
        drawn(&t, reads, !change, &before);
        /* write-combined storage is no spare: once the driver lets go, the job alone holds it */
        struct poulsback_ws_image *image = change ? NULL : frame_storage(before.handle);
        CHECK(change || image);
        draw_ends(when);
        whole ? load(&t, 0, 0, width, height) : part(&t);
        drawn(&t, reads, false, &after);
        /* The draw before keeps the texels it saw. Without a copy, a write into write-back storage
         * waits for the job. */
        if (!change || when == IN_FRAME || (when == JOB_RUNS && reads == COPY)) {
            CHECK(after.handle != before.handle);
            (void)captable_bo(before.handle, held, before.bytes);
            CHECK(!memcmp(held, before.words, before.bytes));
        }
        CHECK(!image || !poulsback_ws_image_unref(image));
        captable_jobs_run(false);
        GL(Finish)();
        /* write-combined storage given up is gone once its job has ended */
        CHECK(change || captable_bytes() == bytes);
        jobs(9); /* an apron copy rebuilt again within fewer is given up */
    }
    case_ends(&t.name, 1, reads == OWN);
}
/* A frame reads both the rows and their first copy when the texels change: the rows get new storage
 * and the copy goes with the old. */
static void rows_and_copy(void)
{
    static struct texture t;
    static struct sampled rows, copy, after;
    texture_new(&t, 128, 64, COPY);
    for (unsigned edge = 0; edge < 2; edge++)
        GL(TexParameteri)(GL_TEXTURE_2D, edge ? GL_TEXTURE_WRAP_T : GL_TEXTURE_WRAP_S,
                          GL_CLAMP_TO_EDGE);
    drawn(&t, OWN, false, &rows);
    for (unsigned edge = 0; edge < 2; edge++)
        GL(TexParameteri)(GL_TEXTURE_2D, edge ? GL_TEXTURE_WRAP_T : GL_TEXTURE_WRAP_S, GL_REPEAT);
    drawn(&t, COPY, true, &copy);
    part(&t);
    drawn(&t, COPY, false, &after);
    case_ends(&t.name, 1, 0);
}
/* No memory for a copy, the first or the write-back one after a change. */
static void copy_refused(unsigned width, unsigned height)
{
    static struct texture t;
    static struct sampled s;
    texture_new(&t, width, height, COPY);
    for (unsigned change = 0; change < 2; change++) {
        captable_refuse(4096, 3); /* for the words kept twice, then for new ones */
        drawn(&t, OWN, false, &s);
        captable_refuse(0, 0);
        GL(Finish)();
        drawn(&t, COPY, !change, &s);
        jobs(9);
        part(&t);
    }
    case_ends(&t.name, 1, 0);
}
/* No memory for a move: the texture stays where it is for good, and no other asks in its picture.
 * No memory for the way back: the write goes to the write-combined storage, and the next one
 * asks. */
static void move_refused(void)
{
    static struct texture t[2];
    static struct sampled s;
    for (unsigned i = 0; i < 2; i++)
        texture_new(&t[i], 128, 64, OWN);
    for (unsigned picture = 0; picture < 3; picture++) {
        captable_refuse(4096, picture == 1);
        for (unsigned i = 0; i < 2; i++) {
            GL(BindTexture)(GL_TEXTURE_2D, t[i].name);
            drawn(&t[i], OWN, picture == 2 && i, &s);
        }
        picture_ends();
    }
    GL(Finish)();
    captable_refuse(4096, 1);
    part(&t[1]);
    drawn(&t[1], OWN, true, &s);
    GL(Finish)();
    CHECK(!slow_reads);
    part(&t[1]);
    drawn(&t[1], OWN, false, &s);
    const GLuint names[] = {t[0].name, t[1].name};
    case_ends(names, 2, 1);
}
/* A picture moves up to 3 MiB in all its frames, or one larger texture up to 6 MiB; the others
 * follow in the next. No picture asks for what never moves, and at the end each texture is in
 * memory once. */
static void budget(void)
{
    enum { COUNT = 7, PICTURES = 6, NEVER = PICTURES };
    static const struct {
        uint16_t side;
        uint8_t moves; /* in this picture */
    } textures[COUNT] = {{512, 1},      {512, 1}, {512, 2},   {1024, 3},
                         {2048, NEVER}, {512, 2}, {32, NEVER}};
    struct pipe_resource *r[COUNT];
    GLuint names[COUNT];
    for (unsigned i = 0; i < COUNT; i++)
        r[i] = levels_new(&names[i], GL_RGBA8, textures[i].side, textures[i].side,
                          util_logbase2(textures[i].side));
    GL(Finish)();
    const uint64_t bytes = captable_bytes();
    for (unsigned frame = 0; frame < 3 * PICTURES; frame++) {
        for (unsigned i = 0; i < COUNT; i++) {
            GL(BindTexture)(GL_TEXTURE_2D, names[i]);
            draw();
            CHECK(own_combined(r[i]) == (textures[i].moves <= frame / 3));
        }
        CHECK(context->texture_move_due == (frame / 3 < 3) && !context->texture_no_memory);
        GL(Finish)();
        CHECK(captable_bytes() <= bytes);
        if (frame % 3 == 2)
            picture_ends();
    }
    /* over 1 MiB: written where it is, without a read */
    GL(BindTexture)(GL_TEXTURE_2D, names[0]);
    static const uint32_t texel = 0x01020304;
    GL(TexSubImage2D)(GL_TEXTURE_2D, 0, 5, 5, 1, 1, GL_BGRA, GL_UNSIGNED_BYTE, &texel);
    draw();
    CHECK(own_combined(r[0]) && !slow_reads);
    /* one that keeps the box's other texels reads them, and comes back */
    struct pipe_context *p = &context->base;
    struct pipe_transfer *transfer;
    const struct pipe_box box = {.x = 5, .y = 5, .width = 2, .height = 1, .depth = 1};
    uint32_t *texels = p->texture_map(p, r[0], 0, PIPE_MAP_WRITE, &box, &transfer);
    CHECK(texels && texels[0] == texel && !texels[1]);
    p->texture_unmap(p, transfer);
    CHECK(!own_combined(r[0]));
    case_ends(names, COUNT, 1);
}
/* A texture of one picture stays where it was made, and the kept words of the others stay. A
 * program that shows no picture has one every 64 frames. */
static void one_picture(void)
{
    static struct texture t;
    texture_new(&t, 128, 64, OWN);
    moved(&t);
    for (unsigned picture = 0; picture < 3; picture++) {
        GLuint name;
        struct pipe_resource *r = levels_new(&name, GL_RGBA8, 64, 64, 6);
        jobs(2);
        CHECK(!own_combined(r) && context->texture_unit[0].resource == r);
        GL(BindTexture)(GL_TEXTURE_2D, t.name);
        draw();
        picture_ends();
        CHECK(context->texture_unit[0].resource == t.resource);
        GL(DeleteTextures)(1, &name);
    }
    GLuint names[2] = {t.name};
    struct pipe_resource *r = levels_new(&names[1], GL_RGBA8, 64, 64, 6);
    jobs(63);
    CHECK(!own_combined(r));
    jobs(2);
    CHECK(own_combined(r));
    case_ends(names, 2, 0);
}
/* A texture that the CPU changes after its first draw, before it has moved: it never does. */
static void changed_early(bool levels)
{
    static struct texture t;
    static struct sampled s;
    texture_new(&t, 128, 64, OWN);
    drawn(&t, OWN, false, &s);
    levels ? GL(GenerateMipmap)(GL_TEXTURE_2D) : part(&t);
    for (unsigned picture = 0; picture < 3; picture++) {
        draw();
        CHECK(!own_combined(t.resource));
        picture_ends();
    }
    case_ends(&t.name, 1, 0);
}
/* The first PDS and fragment chunks of the frame state's arenas leave 105 places. A quiet picture
 * between trials clears the prediction so the same images stay separate. */
static void pressure_edges(void)
{
    static const unsigned counts[] = {87, 88, 89, 90, 91, 104, 105, 106};
    GLuint names[106];
    for (unsigned i = 0; i < ARRAY_SIZE(names); i++)
        levels_new(&names[i], GL_RGBA8, 32, 32, 5);
    for (unsigned k = 0; k < ARRAY_SIZE(counts); k++) {
        const unsigned before = captable_kernel.submits, count = counts[k];
        CHECK(!context->moves.pack);
        for (unsigned i = 0; i < count; i++) {
            GL(BindTexture)(GL_TEXTURE_2D, names[i]);
            draw();
        }
        GL(Finish)();
        CHECK(context->moves.pressure == (count >= 90));
        CHECK(captable_kernel.submits - before == (count > 105 ? 2u : 1u));
        CHECK(!context->moves.bytes);
        picture_ends();
        CHECK(context->moves.pack == (count >= 90));
        draw();
        picture_ends();
    }
    case_ends(names, ARRAY_SIZE(names), 0);
}
/* Many small textures: a picture moves 48. */
static void small_textures(unsigned count)
{
    GLuint names[120];
    struct pipe_resource *r[120];
    const bool pressure = count == 120;
    CHECK(!context->moves.pack && count <= ARRAY_SIZE(names));
    for (unsigned i = 0; i < count; i++)
        r[i] = levels_new(&names[i], GL_RGBA8, 64, 64, 6);
    for (unsigned picture = 0; picture < 4; picture++) {
        for (unsigned i = 0; i < count; i++) {
            GL(BindTexture)(GL_TEXTURE_2D, names[i]);
            draw();
            CHECK(own_combined(r[i]) == (i < picture * 48));
        }
        picture_ends();
        CHECK(context->moves.pack == (pressure && !picture) && !context->moves.pressure);
    }
    /* Only the crowded job triggers packing. Its second picture fits, so later
     * moves stay separate even though the first slots remain in use. */
    struct poulsback_ws_image *a = NULL, *b = NULL;
    uint32_t ha, hb;
    uint64_t va, vb;
    struct poulsback_ws_storage_info info;
    GL(Finish)();
    CHECK(!poulsback_resource_image_acquire(r[1], &a));
    CHECK(!poulsback_resource_image_acquire(r[2], &b));
    CHECK(a != b && poulsback_ws_packed(a) == pressure && poulsback_ws_packed(b) == pressure);
    CHECK(!poulsback_ws_image_gpu(a, &ha, &va) && !poulsback_ws_image_gpu(b, &hb, &vb));
    CHECK((ha == hb) == pressure);
    if (pressure)
        CHECK(!poulsback_ws_image_storage_info(a, &info) && vb >= va + info.bytes);
    CHECK(!poulsback_ws_image_unref(a) && !poulsback_ws_image_unref(b));
    CHECK(!poulsback_resource_image_acquire(r[49], &a));
    CHECK(!poulsback_ws_packed(a) && !poulsback_ws_image_unref(a));
    case_ends(names, count, 0);
}
/* Two quiet sets, then a busy but still fitting working set. The first busy
 * picture trains the next. Only recurring images should move. */
static void late_pressure(bool tiny)
{
    GLuint names[120];
    struct pipe_resource *r[120];
    for (unsigned i = 0; i < ARRAY_SIZE(r); i++)
        r[i] = levels_new(&names[i], GL_RGBA8, tiny ? 32 : 64, tiny ? 32 : 64, tiny ? 5 : 6);
    for (unsigned start = 0; start < ARRAY_SIZE(r); start += 60)
        for (unsigned picture = 0; picture < 3; picture++) {
            for (unsigned i = start; i < start + 60; i++) {
                GL(BindTexture)(GL_TEXTURE_2D, names[i]);
                draw();
            }
            picture_ends();
            CHECK(!context->moves.pack);
        }
    GL(Finish)();
    struct poulsback_ws_image *held = NULL, *now = NULL;
    CHECK(!poulsback_resource_image_acquire(r[0], &held));
    CHECK(poulsback_ws_image_write_combined(held) == !tiny && !poulsback_ws_packed(held));
    for (unsigned picture = 0; picture < 2; picture++) {
        for (unsigned i = 0; i < 96; i++) {
            GL(BindTexture)(GL_TEXTURE_2D, names[picture && !i ? 97 : i]);
            draw();
        }
        CHECK(!context->moves.pressure);
        GL(Finish)();
        CHECK(context->moves.pressure && context->moves.bytes == picture * (256u << 10));
        picture_ends();
        CHECK(!context->moves.pressure && context->moves.pack);
        if (!picture && tiny) {
            /* A different handle from the preceding job occupies the same
             * prediction bucket. It must not match the current image. */
            uint32_t handle;
            uint64_t va;
            CHECK(!poulsback_resource_image_acquire(r[2], &now));
            CHECK(!poulsback_ws_image_gpu(now, &handle, &va) && !poulsback_ws_image_unref(now));
            const unsigned n = ARRAY_SIZE(context->moves.sampled);
            CHECK(context->moves.sampled[handle % n] == handle);
            context->moves.sampled[handle % n] = handle + n;
        }
    }
    CHECK(!poulsback_resource_image_acquire(r[97], &now));
    CHECK(!poulsback_ws_packed(now) && !poulsback_ws_image_unref(now));
    CHECK(!poulsback_resource_image_acquire(r[0], &now));
    CHECK(now == held && !poulsback_ws_image_unref(now) && !poulsback_ws_image_unref(held));
    CHECK(!poulsback_resource_image_acquire(r[1], &now));
    CHECK(poulsback_ws_packed(now) && !poulsback_ws_image_unref(now));
    CHECK(!poulsback_resource_image_acquire(r[2], &now));
    CHECK(poulsback_ws_packed(now) == !tiny && !poulsback_ws_image_unref(now));
    CHECK(!poulsback_resource_image_acquire(r[5], &now));
    CHECK(poulsback_ws_packed(now) == tiny && !poulsback_ws_image_unref(now));
    CHECK(!poulsback_resource_image_acquire(r[6], &now));
    CHECK(!poulsback_ws_packed(now) && !poulsback_ws_image_unref(now));
    case_ends(names, ARRAY_SIZE(names), tiny ? 0 : 4);
}
/* The CPU's reads of a texture that has moved: its texels are right, and the second read, a draw
 * and a change find write-back storage. */
static void read_back(void)
{
    static struct texture t;
    static struct sampled s;
    static uint32_t got[SIDE * SIDE];
    texture_new(&t, 128, 64, OWN);
    moved(&t);
    for (unsigned k = 0; k < 2; k++) {
        GL(GetTexImage)(GL_TEXTURE_2D, 0, GL_BGRA, GL_UNSIGNED_BYTE, got);
        CHECK(!memcmp(got, t.texels, 128 * 64 * 4) && slow_reads == 1 && !own_combined(t.resource));
        drawn(&t, OWN, false, &s);
    }
    part(&t);
    drawn(&t, OWN, false, &s);
    case_ends(&t.name, 1, 1);
}
/* A write that replaces every texel of storage that has moved reads none of it. */
static void replaced(void)
{
    enum { WIDTH = 128 };
    static uint32_t texels[WIDTH * WIDTH], got[WIDTH * WIDTH];
    GLuint name;
    struct pipe_resource *r = levels_new(&name, GL_RGB5, WIDTH, WIDTH, 0);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    for (unsigned picture = 0; picture < 2; picture++) {
        draw();
        CHECK(own_combined(r) == picture);
        picture_ends();
    }
    GL(Finish)();
    for (unsigned i = 0; i < WIDTH * WIDTH; i++)
        texels[i] = (i ^ i / WIDTH) & 1 ? 0xffffffff : 0xff000000;
    GL(TexSubImage2D)(GL_TEXTURE_2D, 0, 0, 0, WIDTH, WIDTH, GL_BGRA, GL_UNSIGNED_BYTE, texels);
    CHECK(!own_combined(r) && !slow_reads);
    GL(GetTexImage)(GL_TEXTURE_2D, 0, GL_BGRA, GL_UNSIGNED_BYTE, got);
    CHECK(!memcmp(got, texels, sizeof(got)));
    case_ends(&name, 1, 0);
}
/* glGenerateMipmap before the first draw, which does not keep the texture from moving whoever makes
 * the levels, also beside a change, and after it: by the GPU, which writes the storage where it is,
 * or by the CPU, which brings it back for good. */
static void mipmaps(GLenum format, unsigned width, unsigned height, bool gpu)
{
    GLuint name;
    struct pipe_resource *r =
        levels_new(&name, format, width, height, util_logbase2(MAX2(width, height)));
    static const uint32_t texel = 0x01020304;
    for (unsigned k = 0; k < 2; k++) {
        GL(GenerateMipmap)(GL_TEXTURE_2D);
        /* the words of the GPU's passes do not outlast the picture */
        CHECK(context->texture_move_due == gpu && !own_combined(r));
        if (!k) {
            GL(TexSubImage2D)(GL_TEXTURE_2D, 0, 5, 5, 1, 1, GL_BGRA, GL_UNSIGNED_BYTE, &texel);
            picture_ends();
        }
    }
    draw();
    CHECK(!own_combined(r));
    picture_ends();
    draw();
    CHECK(own_combined(r) && !slow_reads);
    for (unsigned k = 0; k < 3; k++) {
        GL(GenerateMipmap)(GL_TEXTURE_2D);
        CHECK(slow_reads == !gpu);
        draw();
        CHECK(own_combined(r) == gpu);
        GL(Finish)();
    }
    case_ends(&name, 1, !gpu);
}
/* A texture that a transfer holds open stays where the transfer writes it, and moves later. */
static void mapped(void)
{
    static struct texture t;
    struct pipe_transfer *transfer;
    struct pipe_context *p = &context->base;
    const struct pipe_box box = {.x = 5, .y = 3, .width = 1, .height = 1, .depth = 1};
    struct poulsback_texture_moves moves = {.picture = 1};
    texture_new(&t, 128, 64, OWN);
    uint32_t *texel =
        p->texture_map(p, t.resource, 0, PIPE_MAP_WRITE | PIPE_MAP_DISCARD_RANGE, &box, &transfer);
    CHECK(texel && poulsback_resource_texture_move(t.resource, &moves, true) && !moves.bytes);
    *texel = t.texels[3 * 128 + 5] = 0x12345678;
    p->texture_unmap(p, transfer);
    moved(&t);
    case_ends(&t.name, 1, 0);
}
/* The chip reads a copy that the CPU makes from the texture's own storage: that stays write-back,
 * also where the copy is refused its memory, and the copy is write-combined until a change. */
static void copy_source(GLenum format, unsigned width, unsigned height, bool chain)
{
    static const uint8_t texels[20 * 12 * 4];
    GLuint name;
    struct pipe_resource *r =
        levels_new(&name, format, width, height, chain ? util_logbase2(MAX2(width, height)) : 0);
    if (chain)
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    captable_refuse(4096, 1);
    draw();
    CHECK(!context->texture_unit[0].kept.shadow && !own_combined(r));
    captable_refuse(0, 0);
    GL(Finish)();
    for (unsigned change = 0; change < 4; change++) {
        draw();
        CHECK(copy_combined() == !change && !own_combined(r));
        if (change & 1)
            GL(Finish)();
        GL(TexSubImage2D)(GL_TEXTURE_2D, 0, 9, 7, 20, 12, GL_BGRA, GL_UNSIGNED_BYTE, texels);
    }
    case_ends(&name, 1, 0);
}
/* The rows were drawn first, and moved: the first copy brings them back, for good. */
static void copy_source_late(void)
{
    GLuint name;
    struct pipe_resource *r = levels_new(&name, GL_RGB5, 128, 128, 0);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    draw();
    picture_ends();
    for (unsigned k = 0; k < 4; k++) {
        const GLint wrap = k & 1 ? GL_REPEAT : GL_CLAMP_TO_EDGE;
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
        draw();
        CHECK(context->texture_unit[0].kept.shadow == (k & 1) && own_combined(r) == !k);
        GL(Finish)();
    }
    case_ends(&name, 1, 1);
}
/* A draw into level 0 of the texture NAME, whose job a change of framebuffer submits. */
static void draw_into(GLuint framebuffer, GLuint name)
{
    GLint bound;
    GL(GetIntegerv)(GL_FRAMEBUFFER_BINDING, &bound);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer);
    GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, name, 0);
    CHECK(GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    GL(Disable)(GL_TEXTURE_2D);
    draw();
    GL(Enable)(GL_TEXTURE_2D);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, (GLuint)bound);
}
/* A square keeps its rows, and the copies of them that the unit wraps, until the chip draws into it.
 * Then it has the unit's own order and needs no copy, also after an upload. Without DRAWS nothing is
 * drawn into it after the change of its layout, which keeps the texels. */
static void square_drawn(GLenum format, unsigned side, bool draws)
{
    static const uint8_t some[20 * 12 * 4] = {255};
    uint8_t *texels = malloc((size_t)side * side * 4), *before = malloc((size_t)side * side * 4);
    const unsigned texel = format == GL_RGBA8 ? 4 : 2;
    struct pipe_context *p = &context->base;
    const struct pipe_box all = {.width = (int)side, .height = (int16_t)side, .depth = 1};
    struct pipe_transfer *transfer;
    struct sgx535_texture_layout layout;
    GLuint name, fb;
    struct pipe_resource *r = levels_new(&name, format, side, side, 0);
    CHECK(texels && before);
    for (unsigned i = 0; i < side * side * 4; i++)
        texels[i] = (uint8_t)((i * 2654435761u) >> 24);
    GL(TexSubImage2D)(GL_TEXTURE_2D, 0, 0, 0, side, side, GL_BGRA, GL_UNSIGNED_BYTE, texels);
    draw();
    CHECK(context->texture_unit[0].resource == r && context->texture_unit[0].kept.shadow);
    GL(GenFramebuffers)(1, &fb);
    for (unsigned turn = 0; turn < 3; turn++) {
        const uint8_t *map = p->texture_map(p, r, 0, PIPE_MAP_READ, &all, &transfer);
        CHECK(map);
        for (unsigned y = 0; y < side; y++) {
            if (!turn)
                memcpy(before + y * side * texel, map + y * transfer->stride, side * texel);
            CHECK(turn > (draws ? 0 : 1) ||
                  !memcmp(before + y * side * texel, map + y * transfer->stride, side * texel));
        }
        p->texture_unmap(p, transfer);
        CHECK((!poulsback_resource_texture(r, &layout) && layout.type == SGX535_TEXTYPE_2D) ==
              (turn > 0));
        if (!turn) {
            if (draws)
                draw_into(fb, name);
            else
                poulsback_resource_target(r);
        } else {
            draw();
            CHECK(context->texture_unit[0].resource == r && !context->texture_unit[0].kept.shadow);
            GL(TexSubImage2D)(GL_TEXTURE_2D, 0, 9, 7, 20, 12, GL_BGRA, GL_UNSIGNED_BYTE, some);
        }
        GL(Finish)();
    }
    GL(DeleteFramebuffers)(1, &fb);
    free(before);
    free(texels);
    slow_reads = 0;
    case_ends(&name, 1, 0);
}
/* Words kept for the rows are not taken for the twiddled texels where an image made later has the
 * rows' place in memory: their address and handle, which are given again once they are free. */
static void square_reused(GLenum format, unsigned side)
{
    struct poulsback_ws_image *image;
    struct poulsback_texture_kept *const kept = &context->texture_unit[0].kept;
    GLuint name;
    struct pipe_resource *r = levels_new(&name, format, side, side, 0);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    draw();
    const struct poulsback_texture_kept rows = *kept;
    CHECK(context->texture_unit[0].resource == r && !rows.shadow);
    GL(Finish)();
    poulsback_resource_target(r);
    *kept = rows;
    CHECK(!poulsback_resource_image_acquire(r, &image) &&
          !poulsback_ws_image_gpu(image, &kept->t.handle, &kept->va));
    kept->image = image;
    CHECK(!poulsback_ws_image_unref(image));
    for (unsigned i = 0; i < ARRAY_SIZE(context->texture_cache); i++)
        if (context->texture_cache[i].key.resource == r)
            context->texture_cache[i].kept = *kept;
    draw();
    CHECK(context->texture_unit[0].resource == r && !kept->shadow &&
          memcmp(&kept->t.words, &rows.t.words, sizeof(rows.t.words)));
    GL(Finish)();
    case_ends(&name, 1, 0);
}
/* A blit that turns its box over is a draw into the destination. Over less than a quarter of a square
 * it leaves the rows, over a quarter or more it twiddles them. */
static void square_blits(GLenum format, unsigned side)
{
    struct sgx535_texture_layout layout;
    GLuint name[2], fb[2];
    GLint bound;
    (void)levels_new(&name[0], format, 2 * side, side, 0);
    struct pipe_resource *r = levels_new(&name[1], format, side, side, 0);
    GL(GenFramebuffers)(2, fb);
    GL(GetIntegerv)(GL_FRAMEBUFFER_BINDING, &bound);
    draw_into(fb[0], name[0]);
    GL(BindFramebuffer)(GL_DRAW_FRAMEBUFFER, fb[1]);
    GL(FramebufferTexture2D)(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, name[1], 0);
    GL(BindFramebuffer)(GL_READ_FRAMEBUFFER, fb[0]);
    for (unsigned part = 4; part > 1; part /= 2) {
        const GLint box = (GLint)(side / part);
        const unsigned skipped = context->skipped;
        GL(BlitFramebuffer)(0, 0, box, box, 0, box, box, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        GL(Flush)();
        CHECK(context->skipped == skipped);
        CHECK((!poulsback_resource_texture(r, &layout) && layout.type == SGX535_TEXTYPE_2D) ==
              (part == 2));
    }
    GL(BindFramebuffer)(GL_FRAMEBUFFER, (GLuint)bound);
    GL(Finish)();
    GL(DeleteFramebuffers)(2, fb);
    slow_reads = 0;
    case_ends(name, 2, 0);
}
/* A plain copy from or into a square that the chip draws into is a draw of its own, which waits for
 * none of the jobs before it. One of a small box into a level in the chip's layouts, and one between
 * two other such textures, is the CPU's, which waits. */
static void square_copies(GLenum format, unsigned side)
{
    enum { SQUARE, TWIN, ROWS, CHAIN, TEXTURES };
    static const struct {
        unsigned from, to, part; /* a box of a PARTth of the side */
        bool waits;
    } copies[] = {{SQUARE, TWIN, 1, false},  {SQUARE, TWIN, 2, false}, {SQUARE, TWIN, 4, true},
                  {SQUARE, CHAIN, 1, false}, {SQUARE, CHAIN, 4, true}, {CHAIN, SQUARE, 2, false},
                  {ROWS, SQUARE, 2, false},  {CHAIN, CHAIN, 2, true},  {SQUARE, ROWS, 4, false}};
    GLuint name[TEXTURES], fb;
    GLint bound;
    for (unsigned i = 0; i < TEXTURES; i++)
        levels_new(&name[i], format, i == ROWS ? 2 * side : side, side,
                   i == CHAIN ? util_logbase2(side) : 0);
    GL(GenFramebuffers)(1, &fb);
    GL(GetIntegerv)(GL_FRAMEBUFFER_BINDING, &bound);
    for (unsigned i = 0; i < ARRAY_SIZE(copies); i++) {
        const GLsizei box = (GLsizei)(side / copies[i].part);
        const unsigned skipped = context->skipped;
        /* rows of 16 bits are a level in these layouts, too */
        const bool waits = copies[i].waits || (copies[i].to == ROWS && format != GL_RGBA8);
        GL(Finish)();
        captable_jobs_run(true);
        draw_into(fb, name[copies[i].from]);
        GL(Flush)();
        const unsigned ended = captable_jobs_ended();
        GL(BindFramebuffer)(GL_READ_FRAMEBUFFER, fb);
        GL(BindTexture)(GL_TEXTURE_2D, name[copies[i].to]);
        GL(CopyTexSubImage2D)(GL_TEXTURE_2D, 0, 0, 0, 0, 0, box, box);
        GL(Flush)();
        if ((captable_jobs_ended() != ended) != waits)
            fprintf(stderr, "copy %u: %u jobs ended, before it %u\n", i, captable_jobs_ended(),
                    ended);
        CHECK((captable_jobs_ended() != ended) == waits);
        CHECK(context->skipped == skipped);
        captable_jobs_run(false);
        GL(BindFramebuffer)(GL_FRAMEBUFFER, (GLuint)bound);
    }
    GL(DeleteFramebuffers)(1, &fb);
    slow_reads = 0;
    case_ends(name, TEXTURES, 0);
}
/* A crowded first picture enables sharing on the second. Alternate two
 * packable sizes, a tiny chain and one too large to share. */
static void mixed_chains(void)
{
    static const unsigned sides[] = {64, 128, 32, 64, 256, 128, 64, 128, 64, 64};
    GLuint names[96];
    struct pipe_resource *r[ARRAY_SIZE(names)];
    for (unsigned i = 0; i < ARRAY_SIZE(names); i++) {
        const unsigned side = i < ARRAY_SIZE(sides) ? sides[i] : 32;
        r[i] = levels_new(&names[i], GL_RGBA8, side, side, util_logbase2(side));
    }
    for (unsigned picture = 0; picture < 2; picture++) {
        for (unsigned i = 0; i < ARRAY_SIZE(names); i++) {
            GL(BindTexture)(GL_TEXTURE_2D, names[i]);
            draw();
        }
        picture_ends();
        CHECK(context->moves.pack);
    }
    GL(Finish)();
    /* The first ordinary move stays separate. A single BO holds the three
     * 88 KiB chains and another holds the following four 64x64 chains. */
    struct poulsback_ws_image *image;
    uint32_t handle[ARRAY_SIZE(sides)];
    uint64_t va[ARRAY_SIZE(sides)];
    for (unsigned i = 0; i < ARRAY_SIZE(sides); i++) {
        CHECK(!poulsback_resource_image_acquire(r[i], &image));
        CHECK(poulsback_ws_packed(image) == (i != 0 && i != 2 && i != 4));
        CHECK(!poulsback_ws_image_gpu(image, &handle[i], &va[i]));
        for (unsigned j = 0; j < i; j++) {
            CHECK((handle[i] == handle[j]) == (j && sides[i] == sides[j]));
            CHECK(va[i] != va[j]);
        }
        CHECK(!poulsback_ws_image_unref(image));
    }
    CHECK(va[5] - va[1] == (88u << 10) && va[7] - va[5] == (88u << 10));
    /* Making the middle view writable must leave its neighbours in place. */
    GLuint framebuffer;
    GL(GenFramebuffers)(1, &framebuffer);
    draw_into(framebuffer, names[5]);
    GL(Finish)();
    GL(DeleteFramebuffers)(1, &framebuffer);
    for (unsigned i = 0; i < ARRAY_SIZE(sides); i++) {
        uint32_t h;
        uint64_t address;
        CHECK(!poulsback_resource_image_acquire(r[i], &image));
        CHECK(!poulsback_ws_image_gpu(image, &h, &address));
        if (i == 5)
            CHECK(!poulsback_ws_packed(image) && h != handle[i]);
        else
            CHECK(h == handle[i] && address == va[i]);
        CHECK(!poulsback_ws_image_unref(image));
    }
    /* What a job has written stays by itself, however crowded the next pictures are, and a texture
     * that the application deletes in the picture that would share it is not copied. The first
     * chain moves then, which reads it once. */
    GLuint last;
    (void)levels_new(&last, GL_RGBA8, 64, 64, 6);
    for (unsigned picture = 0; picture < 3; picture++) {
        GL(BindTexture)(GL_TEXTURE_2D, last);
        draw();
        for (unsigned i = 0; i < ARRAY_SIZE(names); i++) {
            GL(BindTexture)(GL_TEXTURE_2D, names[i]);
            draw();
        }
        if (picture == 2)
            GL(DeleteTextures)(1, &last);
        GL(Finish)();
        picture_ends();
        CHECK(context->moves.pack);
    }
    CHECK(!poulsback_resource_image_acquire(r[0], &image));
    CHECK(poulsback_ws_packed(image) && !poulsback_ws_image_unref(image));
    CHECK(!poulsback_resource_image_acquire(r[5], &image));
    CHECK(!poulsback_ws_packed(image) && !poulsback_ws_image_unref(image));
    case_ends(names, ARRAY_SIZE(names), 2);
}
/* A level that is drawn into, before the texture's first draw or after it. The chip's own target
 * moves then, before a job writes it and whatever the picture has moved, and stays, also where the
 * chip makes its other levels. One that the CPU copies to a stage and back is write-back, and if it
 * had moved it is read once. */
static void target(unsigned width, unsigned height, bool moved, bool staged)
{
    static const uint64_t much = UINT64_C(1) << 30;
    GLuint name, framebuffer;
    struct pipe_resource *r =
        levels_new(&name, GL_RGBA8, width, height, util_logbase2(MAX2(width, height)));
    if (moved) {
        draw();
        picture_ends();
        draw();
    }
    CHECK(own_combined(r) == moved);
    GL(GenFramebuffers)(1, &framebuffer);
    context->moves.bytes = much;
    captable_jobs_run(!staged); /* (the kernel's model has no fence for a stage's map) */
    for (unsigned k = 0; k < 3; k++) {
        draw_into(framebuffer, name);
        if (!staged)
            GL(GenerateMipmap)(GL_TEXTURE_2D);
        draw();
        CHECK(own_combined(r) == !staged);
        CHECK(moved || staged || context->moves.bytes > much);
        GL(Finish)();
    }
    picture_ends();
    captable_jobs_run(false);
    GL(DeleteFramebuffers)(1, &framebuffer);
    case_ends(&name, 1, moved && staged);
}
/* A texture whose levels a job still makes when it is bound as a target: it stays, and a draw in a
 * picture after that job moves it. SELF: not one into the texture itself that reads another level,
 * but the next picture's into another target; what the chip drew is in the texture then. */
static void written_target(bool self)
{
    static uint32_t got[SIDE * SIDE];
    GLuint name, framebuffer;
    GLint bound;
    struct pipe_resource *r = levels_new(&name, GL_RGBA8, 128, 128, 7);
    GL(Finish)();
    GL(GetIntegerv)(GL_FRAMEBUFFER_BINDING, &bound);
    GL(GenFramebuffers)(1, &framebuffer);
    captable_jobs_run(true);
    GL(GenerateMipmap)(GL_TEXTURE_2D);
    draw_into(framebuffer, name);
    draw();
    CHECK(!own_combined(r));
    picture_ends();
    draw();
    CHECK(!own_combined(r));
    if (self) {
        GL(TexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 1);
        GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer);
        draw();
        CHECK(!own_combined(r) && context->scene_target == r);
    }
    captable_jobs_run(false);
    GL(Finish)();
    picture_ends();
    draw();
    CHECK(own_combined(r) == !self);
    if (self) {
        CHECK(context->scene_target == r);
        chip.target = r;
        picture_ends();
        GL(BindFramebuffer)(GL_FRAMEBUFFER, (GLuint)bound);
        draw();
        CHECK(!chip.target && own_combined(r));
        GL(GetTexImage)(GL_TEXTURE_2D, 0, GL_BGRA, GL_UNSIGNED_BYTE, got);
        for (unsigned i = 0; i < 128 * 128; i++)
            CHECK(got[i] == DRAWN * 0x01010101u);
    }
    GL(DeleteFramebuffers)(1, &framebuffer);
    case_ends(&name, 1, self);
}
/* What a job writes into a level, a slice or, as a copy, into a one-level texture's rows is in the
 * texture when the job has ended, whatever another context does to it between the choice of the
 * job's target and the submission. So is what another context uploads meanwhile into a part that
 * the job loads and stores; a slice's volume takes no upload then. */
enum { WIDTH = 64, LAYERS = 4 };
/* The bound volume of WIDTH x WIDTH x LAYERS and LAST more levels in one resource, each byte 0. */
static struct pipe_resource *volume_new(GLuint *name, unsigned last)
{
    static const uint32_t texels[WIDTH * WIDTH * LAYERS];
    GL(GenTextures)(1, name);
    GL(BindTexture)(GL_TEXTURE_3D, *name);
    GL(TexStorage3D)(GL_TEXTURE_3D, (GLsizei)last + 1, GL_RGBA8, WIDTH, WIDTH, LAYERS);
    for (unsigned level = 0; level <= last; level++)
        GL(TexSubImage3D)(GL_TEXTURE_3D, (GLint)level, 0, 0, 0, (GLsizei)u_minify(WIDTH, level),
                          (GLsizei)u_minify(WIDTH, level), (GLsizei)u_minify(LAYERS, level),
                          GL_BGRA, GL_UNSIGNED_BYTE, texels);
    struct pipe_resource *r = _mesa_lookup_texture(gl, *name)->pt;
    CHECK(GL(GetError)() == GL_NO_ERROR && r && r->last_level == last);
    return r;
}
/* The bytes of the bound texture's level 0 are DRAWN, and UPLOADED in the part that was. */
static void drawn_beside(GLenum shape)
{
    static uint32_t got[WIDTH * WIDTH * LAYERS];
    const unsigned layers = shape == GL_TEXTURE_3D ? LAYERS : 1;
    GL(GetTexImage)(shape, 0, GL_BGRA, GL_UNSIGNED_BYTE, got);
    for (unsigned i = 0; i < WIDTH * WIDTH * layers; i++) {
        const unsigned x = i % WIDTH - PART_AT, y = i / WIDTH % WIDTH - PART_AT;
        const bool uploaded = chip.uploaded && x < PART && y < PART &&
                              i / (WIDTH * WIDTH) == (layers > 1 ? PART_LAYER : 0);
        CHECK(got[i] == (uploaded ? UPLOADED : DRAWN) * 0x01010101u);
    }
}
enum written_by { FRAME, SLICE, ROWS };
enum beside { ALONE, BESIDE, UPLOAD };
static void two_contexts(enum written_by by, enum beside other)
{
    const GLenum shape = by == SLICE ? GL_TEXTURE_3D : GL_TEXTURE_2D;
    GLuint name, framebuffer;
    struct pipe_resource *r;
    if (by == SLICE) {
        r = volume_new(&name, 0);
    } else {
        r = levels_new(&name, GL_RGBA8, WIDTH, WIDTH, by == ROWS ? 0 : 6);
    }
    GL(GenFramebuffers)(1, &framebuffer);
    GL(Finish)();
    chip.other = other ? context->base.screen->context_create(context->base.screen, NULL, 0) : NULL;
    CHECK(!chip.other == !other);
    chip.jobs = chip.loaded = 0;
    chip.upload = other == UPLOAD, chip.uploaded = false;
    if (by == ROWS) {
        draw();
        GL(Finish)();
        chip.target = r;
        GL(CopyTexSubImage2D)(shape, 0, 0, 0, 0, 0, TARGET, TARGET);
    } else {
        GLint bound;
        GL(GetIntegerv)(GL_FRAMEBUFFER_BINDING, &bound);
        chip.target = r;
        GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer);
        if (by == SLICE) {
            GL(FramebufferTexture3D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, shape, name, 0, 1);
        } else {
            GL(FramebufferTexture2D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, shape, name, 0);
        }
        CHECK(GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
        GL(Disable)(GL_TEXTURE_2D);
        draw();
        GL(Enable)(GL_TEXTURE_2D);
        GL(BindFramebuffer)(GL_FRAMEBUFFER, (GLuint)bound);
    }
    GL(Finish)();
    CHECK(!chip.target && chip.jobs == 1);
    const unsigned slow = slow_reads;
    CHECK(other != UPLOAD || (chip.loaded && chip.uploaded == (by == FRAME)));
    drawn_beside(shape);
    chip.upload = false;
    uint64_t charged;
    CHECK(
        !poulsback_resource_texture_rename(r, UINT64_MAX, false, &charged)); /* nothing holds it */
    CHECK(slow_reads <= slow + 1);
    slow_reads = 0;
    if (other)
        chip.other->destroy(chip.other);
    chip.other = NULL;
    GL(DeleteFramebuffers)(1, &framebuffer);
    case_ends(&name, 1, 0);
}
/* A draw into slice LAYER of the bound volume. */
static void slice_drawn(GLint layer)
{
    GLint name;
    GL(GetIntegerv)(GL_TEXTURE_BINDING_3D, &name);
    GL(FramebufferTexture3D)(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_3D, (GLuint)name, 0,
                             layer);
    CHECK(GL(CheckFramebufferStatus)(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    draw();
}
/* P's flush before it waits for the volume's job, without a lock: that job ends, and the next slice
 * opens. */
static void slice_opens(struct pipe_context *p, struct pipe_fence_handle **fence, unsigned flags)
{
    chip.busy = false;
    slice_drawn(3);
    p->flush = context->base.flush;
    p->flush(p, fence, flags);
}
/* A context finds the volume without an owner and waits for the job of one slice, to upload a part
 * or to make the LEVELS. Meanwhile the next slice takes the volume's storage. What the CPU then
 * writes and what that slice's job writes are both in the texture. */
static void slice_in_wait(bool levels)
{
    GLuint name, framebuffer;
    GLint bound;
    struct pipe_resource *r = volume_new(&name, levels ? 6 : 0);
    struct pipe_context *p = context->base.screen->context_create(context->base.screen, NULL, 0);
    CHECK(p);
    GL(GetIntegerv)(GL_FRAMEBUFFER_BINDING, &bound);
    GL(GenFramebuffers)(1, &framebuffer);
    GL(Finish)();
    GL(Disable)(GL_TEXTURE_2D);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, framebuffer);
    slice_drawn(0);
    GL(Flush)();
    CHECK(own_combined(r));
    chip.jobs = chip.loaded = 0;
    chip.target = r, chip.upload = true, chip.uploaded = false;
    chip.busy = true;
    p->flush = slice_opens;
    if (levels)
        CHECK(poulsback_resource_generate_mipmap(p, r, r->format, 0, 6, 0, LAYERS - 1));
    else
        CHECK(chip.uploaded = uploads(p, r));
    CHECK(!chip.busy && chip.loaded && !chip.jobs);
    GL(BindFramebuffer)(GL_FRAMEBUFFER, (GLuint)bound);
    GL(Enable)(GL_TEXTURE_2D);
    draw();
    GL(Finish)();
    CHECK(!chip.target && chip.jobs == 1);
    drawn_beside(GL_TEXTURE_3D);
    chip.upload = false;
    CHECK(slow_reads <= 1 + levels);
    slow_reads = 0;
    p->destroy(p);
    GL(DeleteFramebuffers)(1, &framebuffer);
    case_ends(&name, 1, 0);
}
/* A frame that the kernel has no room for is dropped: until then its target gets no other storage,
 * and afterwards it does. */
static void dropped(void)
{
    GLuint name;
    struct pipe_resource *r = levels_new(&name, GL_RGBA8, TARGET, TARGET, 6);
    struct pipe_context *p = context->base.screen->context_create(context->base.screen, NULL, 0);
    const struct pipe_framebuffer_state fb = {.width = TARGET,
                                              .height = TARGET,
                                              .nr_cbufs = 1,
                                              .cbufs = {{.texture = r, .format = r->format}}};
    const struct pipe_scissor_state part = {.maxx = TARGET / 2, .maxy = TARGET};
    const union pipe_color_union colour = {.f = {1, 1, 1, 1}};
    uint64_t charged;
    CHECK(p);
    GL(Finish)();
    p->set_framebuffer_state(p, &fb);
    const uint64_t bytes = captable_bytes();
    captable_scene(UINT64_C(1) << 20);
    p->clear(p, PIPE_CLEAR_COLOR0, UINT32_MAX, UINT8_MAX, &part, &colour, 1, 0);
    CHECK(((struct poulsback_context *)p)->scene_target == r);
    CHECK(poulsback_resource_texture_rename(r, UINT64_MAX, false, &charged) == -EOPNOTSUPP);
    captable_budget(bytes);
    const unsigned refused = captable_kernel.refused_submits;
    p->flush(p, NULL, 0);
    CHECK(captable_kernel.refused_submits > refused);
    CHECK(!((struct poulsback_context *)p)->scene_target);
    captable_budget(0);
    CHECK(!poulsback_resource_texture_rename(r, UINT64_MAX, false, &charged));
    p->destroy(p);
    slow_reads = 0;
    case_ends(&name, 1, 0);
}

int main(void)
{
    static const char *const times[TIMES] = {"in its frame", "while its job runs", "after its job"};
    static const struct {
        const char *name;
        unsigned width, height;
        enum reads reads;
    } forms[] = {{"a POT shadow", 128, 64, COPY},
                 {"an apron copy", 100, 60, COPY},
                 {"a mip chain", 128, 64, OWN}};
    static struct pipe_frontend_screen frontend;
    char text[96];
    setvbuf(stdout, NULL, _IOLBF, 0); /* a case that aborts leaves the lines before it */
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_screen *screen = poulsback_drm_screen_create(captable_device(), NULL);
    CHECK(screen);
    frontend.screen = screen;
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    context = (struct poulsback_context *)st->pipe, gl = st->ctx;
    gl_target(TARGET);
    static const float position[] = {-1, -1, 1, -1, -1, 1}, coordinate[] = {0, 0, 3, 0, 0, 3};
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(VertexPointer)(2, GL_FLOAT, 0, position);
    GL(EnableClientState)(GL_TEXTURE_COORD_ARRAY);
    GL(TexCoordPointer)(2, GL_FLOAT, 0, coordinate);
    GL(TexEnvi)(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    GL(Enable)(GL_TEXTURE_2D);
    title = text;
    /* the storage of every frame slot, which no case then adds */
    captable_jobs_run(true);
    jobs(2 * POULSBACK_ENGINE_FRAME_SLOTS);
    captable_jobs_run(false);
    for (unsigned i = 0; i < ARRAY_SIZE(forms); i++)
        for (unsigned k = 0; k < 2 * TIMES; k++) {
            snprintf(text, sizeof(text), "%s, %s changed %s", forms[i].name,
                     k & 1 ? "a part" : "all", times[k / 2]);
            changes(forms[i].width, forms[i].height, forms[i].reads, (enum when)(k / 2), !(k & 1));
        }
    title = "a POT shadow without memory", copy_refused(128, 64);
    title = "an apron copy without memory", copy_refused(100, 60);
    title = "rows and their copy changed in the frame that reads both", rows_and_copy();
    title = "a move without memory", move_refused();
    title = "what a frame moves", budget();
    title = "packing pressure edges", pressure_edges();
    title = "mixed mip chains", mixed_chains();
    title = "small textures", small_textures(60);
    title = "small textures past the BO limit", small_textures(120);
    title = "predict recurring samplers", late_pressure(false);
    title = "predict tiny samplers", late_pressure(true);
    title = "textures of one picture", one_picture();
    title = "a texture changed before it moves", changed_early(false);
    title = "levels made by the CPU before the texture moves", changed_early(true);
    title = "reads of moved storage", read_back();
    title = "moved storage that a write replaces", replaced();
    title = "levels made by the GPU", mipmaps(GL_RGBA8, 128, 128, true);
    title = "levels made by the CPU", mipmaps(GL_RGBA8, 128, 64, false);
    title = "RGB565 levels made by the CPU", mipmaps(GL_RGB5, 256, 256, false);
    title = "a texture mapped as it would move", mapped();
    title = "an odd-sized chain's copy", copy_source(GL_RGBA8, 100, 60, true);
    title = "an RGB565 texture's copy", copy_source(GL_RGB5, 128, 128, false);
    title = "a square of 32 bits that is drawn into", square_drawn(GL_RGBA8, 128, false),
    square_drawn(GL_RGBA8, 128, true);
    title = "a square of 16 bits that is drawn into", square_drawn(GL_RGB5, 64, false),
    square_drawn(GL_RGB5, 64, true);
    title = "a square's kept words of 32 bits", square_reused(GL_RGBA8, 128);
    title = "a square's kept words of 16 bits", square_reused(GL_RGB5, 64);
    title = "blits into a square of 32 bits", square_blits(GL_RGBA8, 128);
    title = "blits into a square of 16 bits", square_blits(GL_RGB5, 64);
    title = "copies of squares of 32 bits", square_copies(GL_RGBA8, 128);
    title = "copies of squares of 16 bits", square_copies(GL_RGB5, 64);
    title = "an R8 texture's copy", copy_source(GL_R8, 256, 128, false);
    title = "a copy after its source has moved", copy_source_late();
    title = "a target first, then drawn", target(128, 128, false, false);
    title = "a moved texture as the chip's target", target(128, 128, true, false);
    title = "a target through a stage first", target(128, 64, false, true);
    title = "a moved texture as a target through a stage", target(128, 64, true, true);
    title = "a target that a job writes as it would move", written_target(false);
    title = "a target that its own frame reads", written_target(true);
    title = "a level drawn into as another context uploads", two_contexts(FRAME, UPLOAD);
    title = "a slice drawn into as another context uploads", two_contexts(SLICE, UPLOAD);
    title = "a slice that opens as another context waits to upload", slice_in_wait(false);
    title = "a slice that opens as another context waits to make levels", slice_in_wait(true);
    for (enum beside other = ALONE; other <= BESIDE; other++) {
        title = other ? "a level drawn into beside another context" : "a level drawn into";
        two_contexts(FRAME, other);
        title = other ? "a slice drawn into beside another context" : "a slice drawn into";
        two_contexts(SLICE, other);
        title = other ? "rows copied into beside another context" : "rows copied into";
        two_contexts(ROWS, other);
    }
    title = "a target whose frame is dropped", dropped();
    title = "the end";
    st_destroy_context(st);
    screen->destroy(screen);
    CHECK(!captable_held());
    return 0;
}

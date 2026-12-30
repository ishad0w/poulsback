// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What writes into buffers cost while queued frames read them, through a GL context of the locked
 * Mesa on the product's screen and context, over the capability table's kernel
 * (test_captable_kernel.c), whose jobs run on until something waits for them:
 *
 * - An application that records some of its display lists again in each frame: they go into space
 *   that no list had, so that hardly any 1 MiB buffer of lists is copied
 *   (patches/display-list-pool.patch).
 * - A program that writes a few bytes into a large buffer before each draw and draws those: the
 *   buffer is not copied again each time, and nothing waits
 *   (docs/internals/mesa/resources.md#buffers-written-in-parts).
 * - A program that maps a whole buffer unsynchronized for each draw, writes and flushes a part and
 *   draws it: nothing is copied, nothing waits, and the hardware gets 32 of the calls as one
 *   (docs/internals/mesa/draw-state.md#maps-beside-open-calls).
 * - A program that draws with glBegin between changes of state: Mesa maps its buffer once for each
 *   512 KiB of vertices, not for each draw, names every byte it writes and has nothing copied, and
 *   each draw reads its own vertices (patches/vertex-buffer-mapped.patch). Feedback and selection
 *   read them from the mapped buffer.
 * - No write of any kind changes a byte that a queued or running job reads, and the vertices that
 *   each draw names are what the program wrote last: 20000 writes and draws in any order, from two
 *   contexts, some in the middle of the other's draw.
 *
 * usage: poulsback-buffer-writes */
#include "test_captable.h"
#include "poulsback_context_private.h"
#include "poulsback_public.h"
#include "poulsback_resource.h"
#include "poulsback_slab.h"
#include "pipe/p_screen.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            _exit(1);                                                                              \
        }                                                                                          \
    } while (0)
#include "test_gl_context.h"

/* The bytes copied out of busy storage that a write replaced, since the last reset. */
static uint64_t copied;
int __real_poulsback_slab_rename(struct poulsback_slab *, struct poulsback_slab_entry **, uint64_t,
                                 uint64_t, bool);
int __wrap_poulsback_slab_rename(struct poulsback_slab *, struct poulsback_slab_entry **, uint64_t,
                                 uint64_t, bool);
int __wrap_poulsback_slab_rename(struct poulsback_slab *s, struct poulsback_slab_entry **entry,
                                 uint64_t offset, uint64_t bytes, bool zero)
{
    const struct poulsback_slab_entry *old = *entry;
    const uint64_t size = old->size;
    const int e = __real_poulsback_slab_rename(s, entry, offset, bytes, zero);
    if (!e && *entry != old)
        copied += size - bytes;
    return e;
}

/* ---- what the queued jobs read ---- */
/* The two buffers of any_order, by their sizes; BYTES is what the program wrote, where KNOWN. */
#define VERTICES 1024u /* of 16 bytes */
#define INDICES 2048u  /* of 2 bytes */
#define VERTEX_BYTES (16u * VERTICES)
#define INDEX_BYTES (2u * INDICES)
static struct stored {
    GLenum target;
    GLuint buffer;
    unsigned size;
    unsigned first, end; /* the bytes drawn since the last glFinish or new storage */
    uint8_t bytes[VERTEX_BYTES];
    bool known[VERTEX_BYTES];
} stored[2] = {{.target = GL_ARRAY_BUFFER, .size = VERTEX_BYTES},
               {.target = GL_ELEMENT_ARRAY_BUFFER, .size = INDEX_BYTES}};
/* What a job that has not ended reads: the storage, and its bytes when the job was made. Bytes that
 * nothing wrote are undefined, and may change. */
static struct reading {
    const uint8_t *at;
    struct {
        uint8_t byte;
        bool known;
    } *was;
    size_t bytes;
    unsigned job;
} *reading;
static unsigned readings, fetches[2], copies, kept_copies, draws;
static struct poulsback_resource_gpu vertex_storage;
static struct {
    const uint8_t *cpu;
    uint64_t va;
    uint32_t bytes;
} stream; /* the last piece of a frame's stream */
static void job_reads(const struct pipe_resource *base, uint64_t first, uint64_t end,
                      const struct poulsback_resource_gpu *storage)
{
    const unsigned k = base->width0 == INDEX_BYTES;
    if (base->width0 != stored[k].size)
        return;
    if (!k)
        vertex_storage = *storage;
    const uint8_t *at = (const uint8_t *)storage->cpu + first;
    const size_t bytes = (size_t)(end - first);
    CHECK((reading = realloc(reading, (readings + 1u) * sizeof(*reading))));
    struct reading *r = &reading[readings++];
    *r = (struct reading){at, malloc(bytes * sizeof(*r->was)), bytes, captable_kernel.submits + 1u};
    CHECK(r->was);
    for (size_t i = 0; i < bytes; i++) {
        r->was[i].byte = at[i], r->was[i].known = stored[k].known[first + i];
        CHECK(!r->was[i].known || at[i] == stored[k].bytes[first + i]);
    }
    fetches[k]++;
}
static void reads_unchanged(void)
{
    unsigned kept = 0;
    for (unsigned i = 0; i < readings; i++) {
        if (reading[i].job <= captable_jobs_ended()) {
            free(reading[i].was);
            continue;
        }
        for (size_t j = 0; j < reading[i].bytes; j++)
            CHECK(!reading[i].was[j].known || reading[i].was[j].byte == reading[i].at[j]);
        reading[kept++] = reading[i];
    }
    readings = kept;
}
/* The vertices of each glBegin batch: a colour and a position, whose x is the batch's number. */
#define BATCHES 6000u
#define BATCH_BYTES (4u * 8u * 4u)
static struct {
    bool on;
    unsigned maps, batches;
    uint64_t named;
    struct {
        const float *vertices;
        unsigned job;
    } read[BATCHES];
    void *(*map)(struct pipe_context *, struct pipe_resource *, unsigned, unsigned,
                 const struct pipe_box *, struct pipe_transfer **);
    void (*flush)(struct pipe_context *, struct pipe_transfer *, const struct pipe_box *);
} begin;
static void begin_reads(uint64_t first, uint64_t end, const struct poulsback_resource_gpu *storage)
{
    const float *const vertices =
        (const float *)(const void *)((const uint8_t *)storage->cpu + first);
    const unsigned n = begin.batches;
    CHECK(end - first == BATCH_BYTES);
    if (n && begin.read[n - 1u].vertices == vertices)
        return; /* a draw asks for its vertices twice */
    CHECK(n < BATCHES);
    begin.read[n].vertices = vertices;
    begin.read[n].job = captable_kernel.submits + 1u;
    begin.batches++;
}
/* Of the jobs that have not ended, whose storage nothing else may have. */
static void begin_reads_right(void)
{
    for (unsigned n = begin.batches; n-- && begin.read[n].job > captable_jobs_ended();)
        for (unsigned v = 0; v < 4; v++)
            CHECK(begin.read[n].vertices[8u * v + 4u] == (float)n);
}
int __real_poulsback_resource_buffer_fetch(struct pipe_resource *, uint64_t, uint64_t, uint64_t,
                                           struct poulsback_resource_gpu *);
int __wrap_poulsback_resource_buffer_fetch(struct pipe_resource *, uint64_t, uint64_t, uint64_t,
                                           struct poulsback_resource_gpu *);
int __wrap_poulsback_resource_buffer_fetch(struct pipe_resource *base, uint64_t sequence,
                                           uint64_t first, uint64_t end,
                                           struct poulsback_resource_gpu *out)
{
    const int e = __real_poulsback_resource_buffer_fetch(base, sequence, first, end, out);
    if (!e && sequence)
        job_reads(base, first, end, out);
    if (!e && sequence && begin.on)
        begin_reads(first, end, out);
    return e;
}
/* The other context writes a whole buffer again, with the same bytes, in the middle of a draw. Where
 * that gives the buffer new storage, another buffer may own the old by then: until RESTORED, LOST
 * is its place, and it holds no vertices. */
static struct pipe_context *other;
static unsigned losses;
static uint8_t *lost, held[VERTEX_BYTES];
static void replace(struct pipe_resource *r)
{
    struct pipe_context *const by = other;
    struct poulsback_resource_gpu was, now;
    other = NULL; /* what it draws meanwhile is replaced by nobody */
    CHECK(!lost && !__real_poulsback_resource_buffer_fetch(r, 0, 0, VERTEX_BYTES, &was));
    by->buffer_subdata(by, r, PIPE_MAP_WRITE, 0, VERTEX_BYTES, stored[0].bytes);
    CHECK(!__real_poulsback_resource_buffer_fetch(r, 0, 0, VERTEX_BYTES, &now));
    other = by;
    if (now.cpu == was.cpu)
        return;
    lost = (uint8_t *)(uintptr_t)was.cpu;
    memcpy(held, lost, VERTEX_BYTES);
    memset(lost, 0xa5, VERTEX_BYTES);
}
static void restored(void)
{
    if (lost)
        memcpy(lost, held, VERTEX_BYTES);
    lost = NULL;
}
/* What is to be replaced when the memory for a copy is at hand and nothing is copied yet: of vertices
 * in the frame's stream, and of a draw's rows, whose uploader ROWS is. */
static struct pipe_resource *copy_from;
static const struct u_upload_mgr *rows;
static void copy_begins(void)
{
    struct pipe_resource *const r = copy_from;
    copy_from = NULL;
    if (r)
        replace(r), losses += lost != NULL;
}
int __real_poulsback_ws_render_stream(struct poulsback_ws_render *, uint32_t, uint32_t, void **,
                                      uint64_t *, uint32_t *);
int __wrap_poulsback_ws_render_stream(struct poulsback_ws_render *, uint32_t, uint32_t, void **,
                                      uint64_t *, uint32_t *);
int __wrap_poulsback_ws_render_stream(struct poulsback_ws_render *render, uint32_t bytes,
                                      uint32_t align, void **cpu, uint64_t *va, uint32_t *handle)
{
    const int e = __real_poulsback_ws_render_stream(render, bytes, align, cpu, va, handle);
    if (!e)
        stream.cpu = *cpu, stream.va = *va, stream.bytes = bytes;
    if (!rows)
        copy_begins();
    return e;
}
void __real_u_upload_alloc_ref(struct u_upload_mgr *, unsigned, unsigned, unsigned, unsigned *,
                               struct pipe_resource **, void **);
void __wrap_u_upload_alloc_ref(struct u_upload_mgr *, unsigned, unsigned, unsigned, unsigned *,
                               struct pipe_resource **, void **);
void __wrap_u_upload_alloc_ref(struct u_upload_mgr *upload, unsigned min_offset, unsigned size,
                               unsigned align, unsigned *offset, struct pipe_resource **out,
                               void **cpu)
{
    __real_u_upload_alloc_ref(upload, min_offset, size, align, offset, out, cpu);
    if (rows == upload)
        copy_begins();
}
/* The rows of a draw whose arrays have more strides than the hardware takes. */
static unsigned row_draws;
static void rows_checked(const struct poulsback_vertex_plan *p)
{
    struct poulsback_resource_gpu storage;
    CHECK(!p->gather && !__real_poulsback_resource_buffer_fetch(p->upload, 0, 0, 1, &storage));
    for (uint32_t i = 0; i < p->count; i++)
        for (uint32_t row = 0; row < p->vertices; row++) {
            const struct poulsback_element_source *a = &p->source[i];
            const uint32_t at = p->upload_offset + 16u * (row * p->count + i);
            CHECK(!memcmp((const uint8_t *)storage.cpu + at,
                          stored[0].bytes + a->first + (size_t)row * a->stride, a->bytes));
        }
    row_draws++;
}
/* The vertices that a draw's PDS words name are what the program wrote last. */
int __real_poulsback_vertex_elements_emit(struct poulsback_context *,
                                          const struct poulsback_vertex_plan *, uint64_t,
                                          struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_vertex_elements_emit(struct poulsback_context *,
                                          const struct poulsback_vertex_plan *, uint64_t,
                                          struct poulsback_frame_gpu_draw *);
int __wrap_poulsback_vertex_elements_emit(struct poulsback_context *c,
                                          const struct poulsback_vertex_plan *p, uint64_t sequence,
                                          struct poulsback_frame_gpu_draw *g)
{
    struct pipe_resource *r =
        c->vb_count && !c->vb[0].is_user_buffer ? c->vb[0].buffer.resource : NULL;
    const bool checked = r && r->width0 == VERTEX_BYTES, copy = p->buffer[0].user;
    static unsigned turn;
    if (checked && other && !p->coalesced && !(++turn & 3u)) {
        if (turn & 4u)
            replace(r);
        else if (copy)
            copy_from = r;
    }
    draws++;
    const int e = __real_poulsback_vertex_elements_emit(c, p, sequence, g);
    restored();
    if (e || !checked)
        return e;
    if (p->coalesced) {
        rows_checked(p);
        return e;
    }
    CHECK(p->count == 2 && g->element_count == 2 && !copy_from);
    const uint8_t *cpu = copy ? stream.cpu : vertex_storage.cpu;
    const uint32_t base = (uint32_t)(copy ? stream.va : vertex_storage.gpu_va),
                   end = copy ? stream.bytes : VERTEX_BYTES;
    for (unsigned k = 0; k < 2; k++) {
        const struct poulsback_element_source *a = &p->source[p->descriptor_source[k]];
        const struct poulsback_frame_gpu_element *b = &g->element[k];
        CHECK(b->stride == 16 && 4u * b->dwords == a->bytes);
        for (uint32_t row = 0; row < p->vertices; row++) {
            const uint32_t at = b->address + 16u * (p->low + row) - base;
            const size_t from = (size_t)a->first + 16u * row;
            CHECK(at <= end - a->bytes);
            for (unsigned i = 0; i < a->bytes; i++)
                CHECK(!stored[0].known[from + i] || cpu[at + i] == stored[0].bytes[from + i]);
        }
    }
    copies += copy ? p->vertices : 0;
    kept_copies += copy && !c->kept.missed; /* the search for a kept draw has just found one */
    return e;
}
int __real_poulsback_resource_buffer_read(struct pipe_resource *, uint64_t, size_t, size_t,
                                          struct poulsback_resource_gpu *);
int __wrap_poulsback_resource_buffer_read(struct pipe_resource *, uint64_t, size_t, size_t,
                                          struct poulsback_resource_gpu *);
int __wrap_poulsback_resource_buffer_read(struct pipe_resource *base, uint64_t sequence,
                                          size_t offset, size_t bytes,
                                          struct poulsback_resource_gpu *out)
{
    const int e = __real_poulsback_resource_buffer_read(base, sequence, offset, bytes, out);
    if (!e && sequence)
        job_reads(base, offset, offset + bytes, out);
    return e;
}

/* ---- display lists ---- */
#define LISTS 100u
#define FRAMES 60u
/* A list of QUADS quadrangles: 128 bytes of vertices and 24 of indices each. */
static void record(GLuint list, unsigned quads)
{
    GL(NewList)(list, GL_COMPILE);
    GL(Begin)(GL_QUADS);
    for (unsigned q = 0; q < quads; q++)
        for (unsigned v = 0; v < 4; v++) {
            GL(Color3f)((float)(q % 7u), (float)v, 0.5f);
            GL(TexCoord2f)((float)(v & 1u), (float)(v >> 1));
            GL(Vertex3f)((float)(v == 1 || v == 2), (float)(v >= 2), (float)q);
        }
    GL(End)();
    GL(EndList)();
}
static void display_lists(void)
{
    unsigned next = 0;
    const GLuint first = GL(GenLists)(LISTS);
    for (unsigned k = 0; k < LISTS; k++)
        record(first + k, 100u + k);
    copied = 0;
    uint64_t held = 0;
    for (unsigned f = 0; f < FRAMES; f++) {
        for (unsigned k = 0; k < 4; k++, next += 37u)
            record(first + next % LISTS, 100u + next % 101u);
        for (unsigned k = 0; k < LISTS; k++)
            GL(CallList)(first + k);
        GL(Flush)();
        held = MAX2(held, captable_bytes());
    }
    const double mib = (double)copied / (1024 * 1024) / FRAMES;
    printf("display lists: %.2f MiB copied a frame, %.0f MiB of buffers at most\n", mib,
           (double)held / (1024 * 1024));
    CHECK(mib <= 0.2);
    GL(DeleteLists)(first, LISTS);
}

/* ---- glBegin ---- */
static void *begin_map(struct pipe_context *p, struct pipe_resource *r, unsigned level,
                       unsigned usage, const struct pipe_box *box, struct pipe_transfer **out)
{
    begin.maps++;
    return begin.map(p, r, level, usage, box, out);
}
static void begin_flush(struct pipe_context *p, struct pipe_transfer *t, const struct pipe_box *box)
{
    begin.named += (unsigned)box->width;
    begin.flush(p, t, box);
}
static void triangle(void)
{
    GL(Begin)(GL_TRIANGLES);
    GL(Vertex2f)(0, 0);
    GL(Vertex2f)(1, 0);
    GL(Vertex2f)(0, 1);
    GL(End)();
}
/* SYNCHRONIZED: with the option force_gl_map_buffer_synchronized every map waits for the GPU, and
 * the buffer is unmapped for each draw, which may then copy its vertices. */
static void begin_vertices(struct st_context *st, bool synchronized)
{
    struct pipe_context *const p = st->pipe;
    GL(Finish)();
    st->ctx->Const.ForceMapBufferSynchronized = synchronized;
    begin.maps = begin.batches = 0;
    begin.named = 0;
    begin.map = p->buffer_map, p->buffer_map = begin_map;
    begin.flush = p->transfer_flush_region, p->transfer_flush_region = begin_flush;
    copied = 0;
    draws = 0;
    begin.on = !synchronized;
    for (unsigned n = 0; n < BATCHES; n++) {
        GL(PointSize)((float)(1u + n % 2u)); /* ends the batch before, and the open calls */
        GL(Begin)(GL_QUADS);
        for (unsigned v = 0; v < 4; v++) {
            GL(Color4f)(0, 1, 0, 1);
            GL(Vertex4f)((float)n, (float)v, 0, 1);
        }
        GL(End)();
        if (n % 100u == 99u) {
            GL(Flush)();
            begin_reads_right();
        }
    }
    begin.on = false;
    CHECK(draws == BATCHES);
    printf("glBegin%s: %u batches drawn, %u maps, %" PRIu64 " bytes named, %" PRIu64 " copied\n",
           synchronized ? ", synchronized" : "", draws, begin.maps, begin.named, copied);
    CHECK(begin.named == (uint64_t)BATCHES * BATCH_BYTES);
    if (synchronized)
        CHECK(begin.maps >= BATCHES);
    else
        CHECK(begin.batches == BATCHES && !copied &&
              begin.maps <= 1u + BATCHES * BATCH_BYTES / (511u * 1024u));

    /* Mesa's own drawing, from the vertices past those that the GPU still reads */
    const unsigned maps = begin.maps;
    GLfloat values[16] = {0};
    GLuint hits[16] = {0};
    GL(FeedbackBuffer)(16, GL_2D, values);
    GL(RenderMode)(GL_FEEDBACK);
    triangle();
    CHECK(GL(RenderMode)(GL_RENDER) == 8 && values[0] == (GLfloat)GL_POLYGON_TOKEN);
    CHECK(values[2] + values[4] + values[6] == 128 && values[3] + values[5] + values[7] == 128);
    GL(SelectBuffer)(16, hits);
    GL(RenderMode)(GL_SELECT);
    GL(InitNames)();
    GL(PushName)(7);
    triangle();
    CHECK(GL(RenderMode)(GL_RENDER) == 1 && hits[0] == 1 && hits[3] == 7);
    CHECK(synchronized || begin.maps == maps + 2u); /* the two that read */
    p->buffer_map = begin.map;
    p->transfer_flush_region = begin.flush;
    GL(PointSize)(1);
    GL(Finish)();
    CHECK(GL(GetError)() == GL_NO_ERROR);
    st->ctx->Const.ForceMapBufferSynchronized = false;
}

/* ---- small writes ---- */
#define LARGE (512u * 1024u)
#define PART 64u
#define DRAWS 100u
enum how { SUBDATA, MAP, STREAM };
enum order { FORWARD, RESTARTED, SCATTERED };
/* Writes PART bytes into a large buffer and draws them, DRAWS times in each frame: one part after
 * the other through the whole buffer, RESTARTED from its start in every frame, after the last one's
 * job has ended, or SCATTERED over it. The large copy of the first write is all that may be copied.
 * A STREAM maps the whole buffer each time, unsynchronized or, from the start again, invalidated,
 * and flushes the part. Nothing is copied for it, and its calls are drawn together, 32 at a time. */
static void small_writes(const char *name, enum how how, enum order order)
{
    static const float quad[PART / 4] = {0, 0, 0, 1, 1, 0, 0, 1, 1, 1, 0, 1, 0, 1, 0, 1};
    static uint8_t fill[LARGE];
    GLuint buffer;
    GL(GenBuffers)(1, &buffer);
    GL(BindBuffer)(GL_ARRAY_BUFFER, buffer);
    GL(BufferData)(GL_ARRAY_BUFFER, LARGE, fill, GL_DYNAMIC_DRAW);
    GL(VertexPointer)(4, GL_FLOAT, 0, NULL);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(DrawArrays)(GL_QUADS, 0, LARGE / 16u);
    GL(Flush)();
    copied = 0;
    const unsigned submits = captable_kernel.submits;
    draws = 0;
    for (unsigned n = 0; n < FRAMES * DRAWS; n++) {
        const unsigned part = order == RESTARTED ? n % DRAWS : order == SCATTERED ? n * 1237u : n;
        const unsigned at = part * PART % LARGE;
        if (how == STREAM) {
            const GLbitfield fresh = at ? GL_MAP_UNSYNCHRONIZED_BIT : GL_MAP_INVALIDATE_BUFFER_BIT;
            uint8_t *p = GL(MapBufferRange)(GL_ARRAY_BUFFER, 0, LARGE,
                                            GL_MAP_WRITE_BIT | GL_MAP_FLUSH_EXPLICIT_BIT | fresh);
            CHECK(p);
            memcpy(p + at, quad, PART);
            GL(FlushMappedBufferRange)(GL_ARRAY_BUFFER, at, PART);
            CHECK(GL(UnmapBuffer)(GL_ARRAY_BUFFER));
        } else if (how == MAP) {
            void *p = GL(MapBufferRange)(GL_ARRAY_BUFFER, at, PART, GL_MAP_WRITE_BIT);
            CHECK(p);
            memcpy(p, quad, PART);
            CHECK(GL(UnmapBuffer)(GL_ARRAY_BUFFER));
        } else
            GL(BufferSubData)(GL_ARRAY_BUFFER, at, PART, quad);
        GL(DrawArrays)(GL_QUADS, (GLint)(at / 16u), 4);
        if (n % DRAWS == DRAWS - 1u) {
            if (order == RESTARTED)
                GL(Finish)();
            else
                GL(Flush)();
        }
    }
    const double each = (double)copied / 1024 / (FRAMES * DRAWS),
                 frame = (double)(captable_kernel.submits - submits) / FRAMES;
    printf("%s: %.2f KiB copied a draw, %.2f jobs and %.2f draws a frame\n", name, each, frame,
           (double)draws / FRAMES);
    CHECK(copied <= (how == STREAM ? 0 : LARGE) && frame <= 1);
    CHECK(how != STREAM || draws <= 5u * FRAMES);
    GL(DisableClientState)(GL_VERTEX_ARRAY);
    GL(DeleteBuffers)(1, &buffer);
}

/* ---- writes and draws in any order ---- */
static uint32_t seed = 1;
static unsigned any(unsigned n)
{
    seed = seed * 1103515245u + 12345u;
    return (seed >> 8) % n;
}
/* New values for the bytes of B from AT on: vertices of any numbers, and indices that name vertices
 * near their own place, so that short lists read short parts. */
static void values(const struct stored *b, unsigned at, unsigned bytes, uint8_t *out)
{
    for (unsigned i = at; i < at + bytes; i += 2u) {
        const unsigned near = any(16), place = MIN2(i / 4u + near, VERTICES - 1u);
        const unsigned v = b == stored ? any(0x4000) : place;
        out[i - at] = (uint8_t)v, out[i + 1u - at] = (uint8_t)(v >> 8);
    }
}
/* After the call that wrote DATA, as it may draw what the context held back before. */
static void wrote(struct stored *b, unsigned at, unsigned bytes, const uint8_t *data)
{
    memcpy(b->bytes + at, data, bytes);
    memset(b->known + at, true, bytes);
}
static void drawn(struct stored *b, unsigned first, unsigned end)
{
    b->first = MIN2(b->first, first), b->end = MAX2(b->end, end);
}
static void undrawn(struct stored *b)
{
    b->first = UINT_MAX, b->end = 0;
}
/* With GL_MAP_FLUSH_EXPLICIT_BIT the whole buffer is mapped, and the part flushed. */
static void map_write(struct stored *b, unsigned at, unsigned bytes, GLbitfield access)
{
    static uint8_t data[VERTEX_BYTES];
    const bool whole = access & GL_MAP_FLUSH_EXPLICIT_BIT;
    uint8_t *p = GL(MapBufferRange)(b->target, whole ? 0 : at, whole ? b->size : bytes,
                                    GL_MAP_WRITE_BIT | access);
    CHECK(p);
    values(b, at, bytes, data);
    memcpy(whole ? p + at : p, data, bytes);
    if (whole)
        GL(FlushMappedBufferRange)(b->target, at, bytes);
    CHECK(GL(UnmapBuffer)(b->target));
    wrote(b, at, bytes, data);
}
static void write_any(void)
{
    static uint8_t data[VERTEX_BYTES];
    struct stored *b = &stored[any(2)];
    const unsigned unit = b == stored ? 16u : 2u, units = b->size / unit;
    const unsigned n = 1u + any(any(8) ? 16u : units), at = any(units - n + 1u);
    const unsigned first = at * unit, bytes = n * unit;
    switch (any(24)) {
    case 0: /* new storage: all of it may be written without a wait */
        GL(BufferData)(b->target, b->size, NULL, GL_STREAM_DRAW);
        memset(b->known, 0, sizeof(b->known));
        undrawn(b);
        if (b != stored)
            map_write(b, 0, b->size, GL_MAP_UNSYNCHRONIZED_BIT);
        break;
    case 1:
        values(b, 0, b->size, data);
        GL(BufferData)(b->target, b->size, data, GL_STREAM_DRAW);
        wrote(b, 0, b->size, data);
        undrawn(b);
        break;
    case 2: { /* the bytes of another part, or of the same */
        const unsigned from = any(units - n + 1u);
        if (b != stored || (from < at + n && at < from + n))
            break;
        GL(CopyBufferSubData)(b->target, b->target, from * unit, first, bytes);
        memcpy(b->bytes + first, b->bytes + from * unit, bytes);
        memcpy(b->known + first, b->known + from * unit, bytes);
        break;
    }
    case 3:
        map_write(b, 0, b->size, GL_MAP_INVALIDATE_BUFFER_BIT);
        undrawn(b);
        break;
    case 4:
    case 5:
    case 6:
    case 7:
        if (first >= b->end || first + bytes <= b->first)
            map_write(b, first, bytes,
                      GL_MAP_UNSYNCHRONIZED_BIT | (any(2) ? GL_MAP_FLUSH_EXPLICIT_BIT : 0u));
        break;
    case 8:
    case 9:
    case 10:
    case 11:
        map_write(b, first, bytes, GL_MAP_INVALIDATE_RANGE_BIT);
        break;
    case 12:
    case 13:
    case 14:
    case 15:
        map_write(b, first, bytes, 0);
        break;
    default:
        values(b, first, bytes, data);
        GL(BufferSubData)(b->target, first, bytes, data);
        wrote(b, first, bytes, data);
    }
}
static void draw_any(void)
{
    if (any(2)) {
        const unsigned n = 3u * (1u + any(any(4) ? 10u : 100u)), first = any(VERTICES - n + 1u);
        GL(DrawArrays)(GL_TRIANGLES, (GLint)first, (GLsizei)n);
        drawn(&stored[0], 16u * first, 16u * (first + n));
        return;
    }
    const unsigned n = 3u * (1u + any(any(8) ? 20u : 300u)), first = any(INDICES - n + 1u);
    const uint16_t *list = (const uint16_t *)(const void *)stored[1].bytes + first;
    if (any(2)) { /* the program's own indices, which joined calls copy */
        GL(BindBuffer)(GL_ELEMENT_ARRAY_BUFFER, 0);
        for (unsigned calls = 1u + any(4); calls--;)
            GL(DrawElements)(GL_TRIANGLES, (GLsizei)n, GL_UNSIGNED_SHORT, list);
        GL(BindBuffer)(GL_ELEMENT_ARRAY_BUFFER, stored[1].buffer);
    } else {
        GL(DrawElements)(GL_TRIANGLES, (GLsizei)n, GL_UNSIGNED_SHORT,
                         (const void *)(uintptr_t)(2u * first));
        drawn(&stored[1], 2u * first, 2u * (first + n));
    }
    for (unsigned i = 0; i < n; i++)
        drawn(&stored[0], 16u * list[i], 16u * (list[i] + 1u));
}
static void buffers_bound(struct st_context *st)
{
    CHECK(st_api_make_current(st, NULL, NULL));
    for (unsigned k = 0; k < 2; k++)
        GL(BindBuffer)(stored[k].target, stored[k].buffer);
    /* Mesa looks for new storage that the other context gave the buffer when the pointer changes. */
    GL(VertexPointer)(2, GL_FLOAT, 16, NULL);
    GL(VertexPointer)(3, GL_FLOAT, 16, NULL);
    GL(ColorPointer)(4, GL_UNSIGNED_BYTE, 16, (const void *)12);
    GL(EnableClientState)(GL_VERTEX_ARRAY);
    GL(EnableClientState)(GL_COLOR_ARRAY);
}
/* The vertices that the next N draws of COUNT vertices copy. */
static unsigned copied_vertices(unsigned n, GLsizei count)
{
    const unsigned before = copies;
    while (n--) {
        GL(DrawArrays)(GL_TRIANGLES, 0, count);
        GL(Flush)();
    }
    drawn(&stored[0], 0, 16u * (unsigned)count);
    return copies - before;
}
/* Of a buffer written in parts a draw copies up to 1 KiB, and none any more long after a write. */
static void copies_end(void)
{
    copied_vertices(1, 3);
    map_write(&stored[0], 0, 16, 0);
    CHECK(!copied_vertices(1, 66) && copied_vertices(100, 3) == 300);
    CHECK(copied_vertices(200, 3) < 600 && !copied_vertices(1, 3));
    map_write(&stored[0], 0, 16, 0);
    CHECK(copied_vertices(1, 63) == 63);
}
/* A call that such a map leaves open is drawn while the buffer is still mapped, too. */
static void drawn_beside_map(void)
{
    draws = 0;
    GL(DrawArrays)(GL_TRIANGLES, 0, 3);
    CHECK(GL(MapBufferRange)(GL_ARRAY_BUFFER, 0, VERTEX_BYTES,
                             GL_MAP_WRITE_BIT | GL_MAP_FLUSH_EXPLICIT_BIT |
                                 GL_MAP_UNSYNCHRONIZED_BIT));
    CHECK(!draws);
    GL(Flush)();
    CHECK(draws == 1);
    CHECK(GL(UnmapBuffer)(GL_ARRAY_BUFFER));
}
/* Arrays of more strides than the hardware takes: the draw copies its rows when it is planned, and
 * nothing holds the storage then but the frame's earlier draws, whose job may end. */
static void rows_replaced(struct st_context *const st[2])
{
    enum { ARRAYS = 5 };
    static const char *const text[2] = {
        "attribute vec2 a, b, c, d, e;\n"
        "void main() { gl_Position = vec4(a + b + c + d + e, 0.0, 1.0); }\n",
        "void main() { gl_FragColor = vec4(1.0); }\n"};
    const GLuint program = GL(CreateProgram)();
    GLint linked = 0;
    for (unsigned i = 0; i < 2; i++) {
        const GLuint shader = GL(CreateShader)(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
        GL(ShaderSource)(shader, 1, &text[i], NULL);
        GL(CompileShader)(shader);
        GL(AttachShader)(program, shader);
    }
    for (GLuint i = 0; i < ARRAYS; i++)
        GL(BindAttribLocation)(program, i, (const char[2]){(char)('a' + i)});
    GL(LinkProgram)(program);
    GL(GetProgramiv)(program, GL_LINK_STATUS, &linked);
    CHECK(linked);
    const struct poulsback_context *c = (const struct poulsback_context *)st[0]->pipe;
    losses = row_draws = 0;
    for (unsigned n = 0; n < 8; n++) {
        GL(DrawArrays)(GL_TRIANGLES, 0, 300);
        drawn(&stored[0], 0, 16u * 300u);
        GL(UseProgram)(program);
        for (GLuint i = 0; i < ARRAYS; i++) {
            GL(VertexAttribPointer)(i, 2, GL_FLOAT, GL_FALSE, (GLsizei)(8u + 4u * i), NULL);
            GL(EnableVertexAttribArray)(i);
        }
        GL(DrawArrays)(GL_TRIANGLES, 0, 99); /* over 1 KiB */
        other = st[1]->pipe, rows = c->row_uploader, copy_from = c->vb[0].buffer.resource;
        GL(Flush)();
        other = NULL, rows = NULL;
        for (GLuint i = 0; i < ARRAYS; i++)
            GL(DisableVertexAttribArray)(i);
        GL(UseProgram)(0);
        buffers_bound(st[0]);
    }
    CHECK(row_draws == 8 && losses == 8 && !copy_from);
    GL(DeleteProgram)(program);
}
static void any_order(struct st_context *const st[2])
{
    static uint8_t data[VERTEX_BYTES];
    for (unsigned k = 0; k < 2; k++) {
        GL(GenBuffers)(1, &stored[k].buffer);
        GL(BindBuffer)(stored[k].target, stored[k].buffer);
        values(&stored[k], 0, stored[k].size, data);
        GL(BufferData)(stored[k].target, stored[k].size, data, GL_DYNAMIC_DRAW);
        wrote(&stored[k], 0, stored[k].size, data);
        undrawn(&stored[k]);
    }
    buffers_bound(st[0]);
    copies_end();
    drawn_beside_map();
    rows_replaced(st);
    losses = 0;
    other = st[1]->pipe;
    for (unsigned n = 0; n < 20000; n++) {
        const unsigned what = any(64);
        if (what < 32)
            write_any();
        else if (what < 61)
            draw_any();
        else if (what == 61)
            GL(Flush)();
        else if (what == 62) {
            const unsigned k = any(2);
            buffers_bound(st[k]);
            other = st[!k]->pipe;
        } else if (!any(4)) {
            GL(Finish)();
            undrawn(&stored[0]), undrawn(&stored[1]);
        }
        reads_unchanged();
        CHECK(GL(GetError)() == GL_NO_ERROR);
    }
    printf("any order: jobs read vertices %u and indices %u times, %u vertices were copied, "
           "%u times for a kept draw\n",
           fetches[0], fetches[1], copies, kept_copies);
    other = NULL;
    CHECK(fetches[0] > 2000 && fetches[1] > 2000 && copies > 10000 && losses > 100 &&
          kept_copies > 1000);
    GL(Finish)();
    reads_unchanged();
    CHECK(!readings);
    free(reading);
    GL(DeleteBuffers)(1, &stored[0].buffer);
    GL(DeleteBuffers)(1, &stored[1].buffer);
}

int main(void)
{
    const int fd = captable_device();
    CHECK(fd >= 0);
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    struct pipe_frontend_screen frontend = {.screen = poulsback_drm_screen_create(fd, NULL)};
    CHECK(frontend.screen && frontend.screen->caps.video_memory == 288);
    struct st_context *st = gl_context_current(&frontend, API_OPENGL_COMPAT, NULL);
    gl_target(64);
    captable_jobs_run(true);

    display_lists();
    begin_vertices(st, false);
    begin_vertices(st, true);
    small_writes("writes", SUBDATA, FORWARD);
    small_writes("writes, idle first", SUBDATA, RESTARTED);
    small_writes("writes here and there", SUBDATA, SCATTERED);
    small_writes("maps", MAP, FORWARD);
    small_writes("maps, idle first", MAP, RESTARTED);
    small_writes("maps here and there", MAP, SCATTERED);
    small_writes("stream", STREAM, FORWARD);
    CHECK(GL(GetError)() == GL_NO_ERROR);
    struct st_context *second = gl_context_current(&frontend, API_OPENGL_COMPAT, st);
    gl_target(64);
    any_order((struct st_context *const[2]){st, second});

    CHECK(st_api_make_current(NULL, NULL, NULL));
    st_destroy_context(second);
    st_destroy_context(st);
    CHECK(!*poulsback_resource_buffers_in_parts(frontend.screen));
    st_screen_destroy(&frontend);
    frontend.screen->destroy(frontend.screen);
    printf("poulsback-buffer-writes: PASS\n");
    return 0;
}

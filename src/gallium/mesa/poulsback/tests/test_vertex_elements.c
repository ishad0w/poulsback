// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* Actual raw-input planner with fake buffer/uploader ownership. The existing
 * slab fixture owns completion/HOLD retention; this checks which storage the
 * planner marks busy, unmap-before-acquire, complete byte extents and rollback. */
#include "poulsback_context_private.h"
#include "poulsback_metrics.h"

struct u_upload_mgr {
    unsigned unused;
};
struct buffer {
    struct pipe_resource base;
    struct poulsback_resource_gpu storage;
};
static unsigned checks, uploads, unmaps, borrows, direct, acquires, releases;
static bool fail_upload, fail_acquire, mapped;
static bool index_case;
static bool vertex_stream_case;
static unsigned index_streams, index_sequences;
static uint32_t index_stream[65536];
static struct buffer packed;
static struct pipe_screen screen;
static uint64_t sequence;
static const uint32_t upload_offset = 48;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x);                                \
            abort();                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

static void destroy(struct pipe_screen *s, struct pipe_resource *r)
{
    CHECK(s == &screen && r == &packed.base);
    releases++;
}
void u_upload_alloc_ref(struct u_upload_mgr *upload, unsigned minimum, unsigned size,
                        unsigned alignment, unsigned *offset, struct pipe_resource **r, void **ptr)
{
    CHECK(upload && !minimum && alignment == 16 && !*r);
    uploads++;
    *ptr = NULL;
    if (fail_upload)
        return;
    packed.storage = (struct poulsback_resource_gpu){90, 0x30000000u, size + upload_offset,
                                                     malloc(size + upload_offset)};
    CHECK(packed.storage.cpu);
    memset((void *)packed.storage.cpu, 0xcc, packed.storage.bytes);
    packed.base.screen = &screen;
    pipe_reference_init(&packed.base.reference, 2); /* uploader and caller */
    *offset = upload_offset;
    *r = &packed.base;
    *ptr = (uint8_t *)packed.storage.cpu + upload_offset;
    mapped = true;
}
void u_upload_unmap(struct u_upload_mgr *upload)
{
    CHECK(upload && mapped);
    mapped = false;
    unmaps++;
}
int poulsback_resource_buffer_borrow(struct pipe_resource *r, const void **out, size_t *bytes)
{
    const struct buffer *b = (const struct buffer *)r;
    if (!r) /* the resource layer's answer for no resource */
        return -EINVAL;
    borrows++;
    *out = b->storage.cpu;
    *bytes = b->storage.bytes;
    return 0;
}
int poulsback_resource_buffer_get(struct pipe_resource *r, uint64_t seq,
                                  struct poulsback_resource_gpu *out)
{
    const struct buffer *b = (const struct buffer *)r;
    if (!r)
        return -EINVAL;
    if (!seq) {
        *out = b->storage;
        return 0;
    }
    CHECK(seq == sequence);
    if (b == &packed) {
        CHECK(!mapped && packed.base.reference.count == 2);
        acquires++;
        if (fail_acquire)
            return -ENOMEM;
    } else
        direct++;
    *out = b->storage;
    return 0;
}
/* the vertex fetch's readers, beside no transfer: the plain ones, each range they are asked for
 * recorded (fetch_ranges) */
static struct {
    const struct pipe_resource *resource;
    uint64_t sequence, first, end;
} fetched[8];
static unsigned fetches;
static void fetch_note(const struct pipe_resource *r, uint64_t seq, uint64_t first, uint64_t end)
{
    if (fetches < ARRAY_SIZE(fetched))
        fetched[fetches].resource = r, fetched[fetches].sequence = seq,
        fetched[fetches].first = first, fetched[fetches].end = end;
    fetches++;
}
int poulsback_resource_buffer_fetch(struct pipe_resource *r, uint64_t seq, uint64_t first,
                                    uint64_t end, struct poulsback_resource_gpu *out)
{
    fetch_note(r, seq, first, end);
    return poulsback_resource_buffer_get(r, seq, out);
}
static const uint32_t in_parts; /* no buffer here is written in parts */
int poulsback_resource_buffer_copied(struct pipe_resource *r, const uint64_t fetch[2], void *out,
                                     size_t *bytes)
{
    (void)r, (void)fetch, (void)out, (void)bytes;
    abort();
}
/* one buffer at a time, while its rows are copied */
static const struct pipe_resource *locked;
const void *poulsback_resource_buffer_lock(struct pipe_resource *r)
{
    CHECK(!locked);
    locked = r;
    return ((const struct buffer *)r)->storage.cpu;
}
void poulsback_resource_buffer_unlock(struct pipe_resource *r)
{
    CHECK(locked == r);
    locked = NULL;
}
int poulsback_resource_buffer_fetch_borrow(struct pipe_resource *r, uint64_t first, uint64_t end,
                                           const void **out, size_t *bytes)
{
    fetch_note(r, 0, first, end);
    return poulsback_resource_buffer_borrow(r, out, bytes);
}
int poulsback_resource_buffer_read(struct pipe_resource *r, uint64_t seq, size_t offset,
                                   size_t bytes, struct poulsback_resource_gpu *out)
{
    (void)offset, (void)bytes;
    return poulsback_resource_buffer_get(r, seq, out);
}
/* The highest of GATHER's COUNT rows, counted from FIRST_VERTEX. */
static uint32_t gather_span(const uint32_t *gather, uint32_t count, uint32_t first_vertex)
{
    uint32_t span = 0;
    for (uint32_t i = 0; i < count; i++) {
        CHECK(gather[i] >= first_vertex);
        span = MAX2(span, gather[i] - first_vertex);
    }
    return span;
}
/* poulsback_vertex_elements_prepare with the bound elements' byte sizes as the element state's
 * create hook derives them (the cases build their states in place). */
static int prepare(struct poulsback_context *c, int32_t bias, uint32_t low, uint32_t high,
                   uint32_t first_vertex, const uint32_t *gather, struct poulsback_vertex_plan *p)
{
    struct state *ve = c->bound[ELEMENTS];
    for (uint32_t i = 0; ve && i < ve->u.ve.count; i++)
        ve->u.ve.bytes[i] = (uint8_t)util_format_get_blocksize(ve->u.ve.element[i].src_format);
    c->buffers_in_parts = &in_parts;
    return poulsback_vertex_elements_prepare(
        c, bias, low, high, first_vertex, gather,
        gather ? gather_span(gather, high - low + 1u, first_vertex) : 0, 0, 0, NULL, p);
}
/* The resource layer's scanned index ranges: kept only while a case asks. */
static bool range_cache;
static unsigned range_lookups, range_hits;
static struct poulsback_index_range kept_range;
/* the flat cache's write counts: none here (no case keeps a flat draw; poulsback-flat-cache does) */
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
bool poulsback_resource_index_range(struct pipe_resource *r, struct poulsback_index_range *range,
                                    uint32_t *writes)
{
    (void)r;
    range_lookups++;
    *writes = 7;
    if (!range_cache || !kept_range.size || kept_range.size != range->size ||
        kept_range.start != range->start || kept_range.count != range->count)
        return false;
    range_hits++;
    *range = kept_range;
    return true;
}
void poulsback_resource_index_range_keep(struct pipe_resource *r,
                                         const struct poulsback_index_range *range, uint32_t writes)
{
    (void)r;
    CHECK(writes == 7);
    if (range_cache)
        kept_range = *range;
}
static unsigned local_calls;
static uint32_t local_stride, local_bytes;
static enum poulsback_local_stage local_stage;
static uint64_t local_address;
static int local_error;
int poulsback_ws_render_witness(struct poulsback_ws_render *render, const char *name,
                                uint32_t *address)
{
    (void)render, (void)name, (void)address;
    CHECK(!"vertex element preparation must not take a truncation witness");
    return -ENODEV;
}
int poulsback_ws_render_local(struct poulsback_ws_render *render, enum poulsback_local_stage stage,
                              uint32_t stride, uint32_t bytes, uint64_t *address)
{
    (void)render;
    local_calls++, local_stage = stage, local_stride = stride, local_bytes = bytes;
    if (local_error)
        return local_error;
    *address = local_address;
    return 0;
}
int poulsback_ws_render_stream(struct poulsback_ws_render *render, uint32_t bytes,
                               uint32_t alignment, void **cpu, uint64_t *address, uint32_t *handle)
{
    (void)render;
    CHECK((index_case || vertex_stream_case) && bytes <= sizeof(index_stream) &&
          alignment == (index_case ? 4u : 16u));
    ++index_streams;
    *cpu = index_stream;
    *address = 0x50010000u;
    *handle = 92;
    return 0;
}

/* The vertex module counts its links (poulsback_metrics.h); the counters' own file, with the
 * resource layer it reports, stays out of this link. No case here links a layout, so the model
 * counts none (poulsback-blitter-shaders asserts the counts of real links). */
static unsigned compiled;
void poulsback_metrics_compiled(enum poulsback_metrics_compile what)
{
    (void)what;
    compiled++;
}
/* The fragment layer's count of bodies without a truncation witness; none is compiled here. */
void poulsback_metrics_loop_unwitnessed(void)
{
}
void poulsback_metrics_work_given_up(void)
{
}
void poulsback_ws_render_sequence(struct poulsback_ws_render *r, uint64_t *address,
                                  uint32_t *handle)
{
    (void)r;
    CHECK(index_case);
    ++index_sequences;
    *address = 0x50000000u;
    *handle = 91;
}

static void one(unsigned count, unsigned vertices, bool constant, bool old_direct)
{
    static const enum pipe_format formats[] = {
        PIPE_FORMAT_R8_UNORM,           PIPE_FORMAT_R8_SNORM,
        PIPE_FORMAT_R8G8B8_USCALED,     PIPE_FORMAT_R16_SNORM,
        PIPE_FORMAT_R16G16B16_FLOAT,    PIPE_FORMAT_R16G16B16_SSCALED,
        PIPE_FORMAT_R16G16B16A16_UNORM, PIPE_FORMAT_R32_FIXED,
        PIPE_FORMAT_R32G32B32_SSCALED,  PIPE_FORMAT_R32G32B32A32_USCALED,
        PIPE_FORMAT_R32_SNORM,          PIPE_FORMAT_R32G32_UNORM,
        PIPE_FORMAT_B8G8R8A8_UNORM,     PIPE_FORMAT_R32G32B32A32_FLOAT};
    struct poulsback_context c = {0};
    struct state ve = {.kind = ELEMENTS, .u.ve.count = count};
    struct buffer source[32] = {0};
    struct poulsback_frame_gpu_draw g = {0}, before;
    struct u_upload_mgr uploader = {0};
    const uint32_t low = 7;
    const int32_t bias = -2;
    unsigned previous_uploads = uploads, previous_direct = direct, previous_borrows = borrows;
    c.bound[ELEMENTS] = &ve;
    c.vb_count = count;
    c.row_uploader = &uploader;
    sequence++;
    for (unsigned i = 0; i < count; i++) {
        unsigned stride = constant ? 0 : old_direct ? 16 : 16u + (count == 5 ? 4u : 3u) * i;
        ve.u.ve.element[i] = (struct pipe_vertex_element){
            .src_offset = old_direct || count == 5 ? 0 : 1,
            .vertex_buffer_index = (uint8_t)i,
            .src_format = old_direct || count == 5
                              ? PIPE_FORMAT_R32G32B32A32_FLOAT
                              : formats[i % (sizeof(formats) / sizeof(formats[0]))],
            .src_stride = stride};
        source[i].storage = (struct poulsback_resource_gpu){100u + i, 0x40000000u + i * 0x100000u,
                                                            32u + (low + vertices) * stride, NULL};
        uint8_t *data = malloc(source[i].storage.bytes);
        CHECK(data);
        for (size_t k = 0; k < source[i].storage.bytes; k++)
            data[k] = (uint8_t)(k * 13u + i * 29u);
        source[i].storage.cpu = data;
        bool user = !old_direct && count != 5 && (i & 1u);
        c.vb[i] = (struct pipe_vertex_buffer){.is_user_buffer = user, .buffer_offset = 0};
        if (user)
            c.vb[i].buffer.user = data;
        else
            c.vb[i].buffer.resource = &source[i].base;
    }
    memset(&g, 0x5a, sizeof(g));
    before = g;
    /* the context's plan is uninitialised stack: prepare reads nothing it did not write
     * (a stale staged flag folded five strides into one slot) */
    struct poulsback_vertex_plan plan;
    memset(&plan, 0xff, sizeof(plan));
    unsigned previous_unmaps = unmaps, previous_acquires = acquires;
    /* Coalesced rows are allocated and written while preparing, before any
     * append: a failed allocation is a capacity miss, never a use mark. */
    int e = prepare(&c, bias, low, low + vertices - 1u, 0, NULL, &plan);
    const unsigned uploaded = old_direct ? 0u : 1u;
    CHECK(!memcmp(&g, &before, sizeof(g)) && uploads == previous_uploads + uploaded &&
          direct == previous_direct && acquires == previous_acquires);
    if (fail_upload) {
        CHECK(e == -ENOMEM && !plan.upload && unmaps == previous_unmaps);
        poulsback_vertex_elements_release(&plan);
        for (unsigned i = 0; i < count; i++)
            free((void *)source[i].storage.cpu);
        return;
    }
    CHECK(!e && !plan.stream_bytes && unmaps == previous_unmaps + uploaded && !mapped);
    CHECK(!plan.upload == old_direct);
    /* A batch boundary changes the use sequence, not the frozen source spans. */
    ++sequence;
    e = poulsback_vertex_elements_emit(&c, &plan, sequence, &g);
    if (fail_acquire) {
        CHECK(e == -ENOMEM && !memcmp(&g, &before, sizeof(g)));
    } else if (old_direct) {
        CHECK(!e && g.element_count == count && uploads == previous_uploads);
        CHECK(direct == previous_direct + count && borrows == previous_borrows);
        for (unsigned i = 0; i < count; i++) {
            CHECK(g.element[i].handle == source[i].storage.handle);
            CHECK(g.element[i].address == source[i].storage.gpu_va - 32u);
            CHECK(g.element[i].dwords == 4 && g.element[i].stride == 16);
        }
    } else {
        unsigned row = count * 16u, rows = constant ? 1u : vertices;
        CHECK(!e && g.element_count == (count + 3u) / 4u);
        CHECK(uploads == previous_uploads + 1 && direct == previous_direct &&
              acquires == previous_acquires + 1);
        CHECK(borrows == previous_borrows); /* GPU metadata includes the same borrowed bytes. */
        const uint8_t *data = packed.storage.cpu;
        for (unsigned k = 0; k < upload_offset; k++)
            CHECK(data[k] == 0xcc);
        for (unsigned k = 0; k < rows; k++)
            for (unsigned i = 0; i < count; i++) {
                const struct pipe_vertex_element *a = &ve.u.ve.element[i];
                unsigned bytes = util_format_get_blocksize(a->src_format);
                const uint8_t *original = source[i].storage.cpu;
                size_t from = a->src_offset + (low + bias + k) * a->src_stride;
                const uint8_t *slot = data + upload_offset + (size_t)k * row + 16u * i;
                CHECK(!memcmp(slot, original + from, bytes));
                for (unsigned pad = bytes; pad < 16; pad++)
                    CHECK(!slot[pad]);
            }
        for (unsigned i = 0; i < g.element_count; i++) {
            unsigned remaining = count - 4u * i;
            CHECK(g.element[i].handle == 90);
            CHECK(g.element[i].address ==
                  packed.storage.gpu_va + upload_offset + 64u * i - (constant ? 0 : low * row));
            CHECK(g.element[i].dwords == (remaining < 4u ? 4u * remaining : 16u));
            CHECK(g.element[i].stride == (constant ? 0 : row));
        }
    }
    poulsback_vertex_elements_release(&plan);
    CHECK(!plan.upload);
    if (!old_direct) {
        CHECK(packed.base.reference.count == 1 && !releases);
        struct pipe_resource *r = &packed.base;
        pipe_resource_reference(&r, NULL);
        CHECK(releases == 1);
        releases = 0;
        free((void *)packed.storage.cpu);
    }
    for (unsigned i = 0; i < count; i++)
        free((void *)source[i].storage.cpu);
}

/* Wide, already padded interleaved data requires no raw-byte upload. Exercise
 * a high sparse binding slot and verify the actual primary PA word layout. */
static void spans(unsigned count, unsigned vertices, bool constant)
{
    const enum pipe_format formats[] = {PIPE_FORMAT_R8_UNORM, PIPE_FORMAT_R16G16_SNORM,
                                        PIPE_FORMAT_R32G32B32_SSCALED,
                                        PIPE_FORMAT_R32G32B32A32_FLOAT};
    struct poulsback_context c = {0};
    struct state ve = {.kind = ELEMENTS, .u.ve.count = count};
    struct buffer resource = {0};
    struct poulsback_frame_gpu_draw g = {0};
    struct poulsback_vertex_plan plan;
    const uint32_t row = count * 16u, low = 7u, offset = 64u;
    const int32_t bias = -2;
    const uint32_t bytes = offset + (low + vertices) * row;
    uint8_t *data = malloc(bytes);
    CHECK(data);
    for (uint32_t i = 0; i < bytes; ++i)
        data[i] = (uint8_t)(i * 13u + 7u);
    resource.storage = (struct poulsback_resource_gpu){117, 0x40000000u, bytes, data};
    c.bound[ELEMENTS] = &ve;
    c.vb_count = PB_VERTEX_BUFFERS;
    c.vb[PB_VERTEX_BUFFERS - 1u] =
        (struct pipe_vertex_buffer){.buffer.resource = &resource.base, .buffer_offset = offset};
    for (uint32_t i = 0; i < count; ++i)
        ve.u.ve.element[i] =
            (struct pipe_vertex_element){.src_offset = i * 16u,
                                         .vertex_buffer_index = PB_VERTEX_BUFFERS - 1u,
                                         .src_format = formats[i % ARRAY_SIZE(formats)],
                                         .src_stride = constant ? 0u : row};
    const unsigned previous_uploads = uploads, previous_direct = direct, previous_unmaps = unmaps,
                   previous_acquires = acquires;
    /* the plan is the caller's uninitialised stack: the bound buffers no element reads (all
     * but the last) must not keep an earlier draw's resource for emit to acquire */
    static struct buffer stale;
    stale.storage = resource.storage;
    for (uint32_t k = 0; k < PB_VERTEX_BUFFERS; ++k)
        plan.buffer[k] = (struct poulsback_element_buffer){.resource = &stale.base};
    CHECK(!prepare(&c, bias, low, low + vertices - 1u, 0, NULL, &plan));
    CHECK(!plan.coalesced && !plan.stream_bytes && !plan.upload_bytes);
    CHECK(plan.element_count == (count + 3u) / 4u);
    ++sequence;
    CHECK(!poulsback_vertex_elements_emit(&c, &plan, sequence, &g));
    CHECK(uploads == previous_uploads && unmaps == previous_unmaps &&
          acquires == previous_acquires && direct == previous_direct + 1u);
    CHECK(g.element_count == plan.element_count);
    for (uint32_t v = 0; v < vertices; ++v) {
        uint8_t pa[SGX535_VERTEX_INPUTS * 16u] = {0};
        uint32_t at = 0;
        for (uint32_t d = 0; d < g.element_count; ++d) {
            const struct poulsback_frame_gpu_element *element = &g.element[d];
            CHECK(element->handle == resource.storage.handle && element->dwords <= 16u);
            const uint64_t address = element->address + (uint64_t)(low + v) * element->stride;
            CHECK(address >= resource.storage.gpu_va &&
                  address + element->dwords * 4u <= resource.storage.gpu_va + bytes);
            memcpy(pa + at, data + (size_t)(address - resource.storage.gpu_va),
                   element->dwords * 4u);
            at += (element->dwords + 3u) / 4u * 16u;
        }
        CHECK(at == count * 16u);
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t from =
                offset + i * 16u + (constant ? 0u : (uint32_t)((int32_t)low + bias) + v) * row;
            CHECK(!memcmp(pa + i * 16u, data + from,
                          util_format_get_blocksize(ve.u.ve.element[i].src_format)));
        }
    }
    free(data);
}

/* One draw's element plan and emit, then its uploaded rows released. ROW: the 16 bytes the PDS
 * would fetch for the first vertex, from the frame stream or from the uploaded rows. */
static void fetch(struct poulsback_context *c, const uint32_t *gather, uint32_t low, uint32_t high,
                  struct poulsback_vertex_plan *plan, struct poulsback_frame_gpu_draw *g,
                  uint8_t row[16])
{
    memset(index_stream, 0xcc, 64);
    CHECK(!prepare(c, 0, low, high, 0, gather, plan));
    ++sequence;
    vertex_stream_case = true;
    CHECK(!poulsback_vertex_elements_emit(c, plan, sequence, g));
    vertex_stream_case = false;
    if (plan->coalesced) {
        memcpy(row, (const uint8_t *)packed.storage.cpu + upload_offset, 16);
        poulsback_vertex_elements_release(plan);
        struct pipe_resource *r = &packed.base;
        pipe_resource_reference(&r, NULL);
        CHECK(releases == 1);
        releases = 0;
        free((void *)packed.storage.cpu);
    } else {
        memcpy(row, index_stream, 16);
        CHECK(((const uint8_t *)index_stream)[16] == 0xcc); /* nothing written past the row */
    }
}

/* The bytes the planner asks the resource layer for, per buffer, when it prepares and emits:
 * the hull of every element's rows on that buffer, the DMA's padding of the last row included
 * (a 3-byte element fetches 4), the same range again at emission under the use sequence, and a
 * stride-0 element its one row; a gathered (coalesced) slice asks for the rows its indices
 * reach. Buffer 0: a vec3 at 0 and a 3-byte element at 12, stride 16, bound at 64; buffer 1: a
 * float at 8, stride 0. */
static void fetch_ranges(void)
{
    struct poulsback_context c = {0};
    struct state ve = {.kind = ELEMENTS, .u.ve.count = 3};
    struct buffer source[2] = {0};
    struct u_upload_mgr uploader = {0};
    struct poulsback_frame_gpu_draw g = {0};
    struct poulsback_vertex_plan plan;
    c.bound[ELEMENTS] = &ve;
    c.vb_count = 2;
    c.row_uploader = &uploader;
    ve.u.ve.element[0] = (struct pipe_vertex_element){
        .src_format = PIPE_FORMAT_R32G32B32_FLOAT, .src_stride = 16, .vertex_buffer_index = 0};
    ve.u.ve.element[1] = (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R8G8B8_USCALED,
                                                      .src_offset = 12,
                                                      .src_stride = 16,
                                                      .vertex_buffer_index = 0};
    ve.u.ve.element[2] = (struct pipe_vertex_element){
        .src_format = PIPE_FORMAT_R32_FLOAT, .src_offset = 8, .vertex_buffer_index = 1};
    for (unsigned i = 0; i < 2; i++) {
        uint8_t *data = calloc(1, 4096);
        CHECK(data);
        source[i].storage =
            (struct poulsback_resource_gpu){200u + i, 0x50000000u + i * 0x100000u, 4096, data};
        c.vb[i] = (struct pipe_vertex_buffer){.buffer.resource = &source[i].base,
                                              .buffer_offset = i ? 0 : 64};
    }
    /* vertices 2..5: [64 + 32, 64 + 12 + 80 + 4) and [8, 12) */
    fetches = 0;
    CHECK(!prepare(&c, 0, 2, 5, 0, NULL, &plan) && !plan.coalesced);
    ++sequence;
    CHECK(!poulsback_vertex_elements_emit(&c, &plan, sequence, &g));
    CHECK(fetches == 4);
    for (unsigned k = 0; k < 4; k++) {
        const unsigned b = k & 1u;
        CHECK(fetched[k].resource == &source[b].base &&
              fetched[k].sequence == (k < 2 ? 0 : sequence));
        CHECK(b ? fetched[k].first == 8 && fetched[k].end == 12
                : fetched[k].first == 96 && fetched[k].end == 160);
    }
    poulsback_vertex_elements_release(&plan);
    /* gathered vertices 2, 5 and 3 from first vertex 2: the same bytes, read to coalesce */
    static const uint32_t gather[3] = {2, 5, 3};
    fetches = 0;
    CHECK(!prepare(&c, 0, 0, 2, 2, gather, &plan) && plan.coalesced);
    CHECK(fetches == 2 && fetched[0].first == 96 && fetched[0].end == 160 &&
          fetched[1].first == 8 && fetched[1].end == 12);
    poulsback_vertex_elements_release(&plan);
    struct pipe_resource *r = &packed.base;
    pipe_resource_reference(&r, NULL);
    CHECK(releases == 1);
    releases = 0;
    free((void *)packed.storage.cpu);
    for (unsigned i = 0; i < 2; i++)
        free((void *)source[i].storage.cpu);
}

/* A vertex shader that reads no input is bound with an empty element list. Its draw fetches
 * the one dummy element the planner adds (a vec4 of zeros at stride 0 in a user buffer) and
 * plans and emits it as the ordinary single-element draw it is, GATHER for a sparse slice's
 * coalesced rows; the bound state stays as it was: a stale vertex buffer under the empty list
 * is neither read nor replaced. */
static void no_inputs(bool gather)
{
    static const uint32_t rows[6] = {0, 1, 2, 2, 1, 0};
    static const uint8_t zero[16];
    struct poulsback_context c = {.buffers_in_parts = &in_parts}, listed = {0}, before;
    struct state ve = {.kind = ELEMENTS}, one_ve = {.kind = ELEMENTS, .u.ve.count = 1};
    uint8_t data[64], dummy_row[16], listed_row[16];
    struct buffer stale = {.storage = {123, 0x40000000u, sizeof(data), data}};
    struct poulsback_vertex_plan plan, same;
    struct poulsback_frame_gpu_draw g = {0}, h = {0};
    struct u_upload_mgr uploader = {0};
    const uint32_t low = gather ? 0u : 3u, high = 5u;
    const uint32_t *order = gather ? rows : NULL;
    memset(data, 0x5a, sizeof(data));
    c.bound[ELEMENTS] = &ve;
    c.vb[0] = (struct pipe_vertex_buffer){.buffer.resource = &stale.base};
    c.vb_count = 1;
    c.row_uploader = &uploader;
    memcpy(&before, &c, sizeof(c));
    /* the same draw with that element bound: R32G32B32A32 at stride 0 over zeros */
    one_ve.u.ve.element[0] =
        (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT};
    listed.bound[ELEMENTS] = &one_ve;
    listed.vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = zero};
    listed.vb_count = 1;
    listed.row_uploader = &uploader;

    /* the slot's components the program is linked with (gpu_draw's default) */
    CHECK(poulsback_vertex_element(PIPE_FORMAT_R32G32B32A32_FLOAT) == 4);
    /* the vertex-buffer claims are the R/RG/RGB/RGBA forms st sends (st_pipe_vertex_format):
     * no L, I, sRGB or depth format, though some share an admitted layout */
    static const enum pipe_format refused[] = {
        PIPE_FORMAT_L8_UNORM,      PIPE_FORMAT_I8_UNORM,
        PIPE_FORMAT_L16_UNORM,     PIPE_FORMAT_I16_UNORM,
        PIPE_FORMAT_L8_SNORM,      PIPE_FORMAT_I8_SNORM,
        PIPE_FORMAT_L16_SNORM,     PIPE_FORMAT_I16_SNORM,
        PIPE_FORMAT_L8_SRGB,       PIPE_FORMAT_R8_SRGB,
        PIPE_FORMAT_R8G8_SRGB,     PIPE_FORMAT_R8G8B8_SRGB,
        PIPE_FORMAT_R8G8B8A8_SRGB, PIPE_FORMAT_Z16_UNORM,
        PIPE_FORMAT_Z32_FLOAT,     PIPE_FORMAT_Z24_UNORM_S8_UINT_AS_R8G8B8A8,
        PIPE_FORMAT_L32_FLOAT,     PIPE_FORMAT_I32_FLOAT};
    for (unsigned i = 0; i < ARRAY_SIZE(refused); i++)
        CHECK(!poulsback_vertex_element(refused[i]));
    static const enum pipe_format admitted[] = {
        PIPE_FORMAT_R8_UNORM,        PIPE_FORMAT_R8G8B8_SNORM,       PIPE_FORMAT_R8G8B8A8_USCALED,
        PIPE_FORMAT_R16G16_SSCALED,  PIPE_FORMAT_R16G16B16A16_UNORM, PIPE_FORMAT_R32_FLOAT,
        PIPE_FORMAT_R32G32B32_FLOAT, PIPE_FORMAT_R32G32_FIXED,       PIPE_FORMAT_R32_UNORM,
        PIPE_FORMAT_B8G8R8A8_UNORM};
    for (unsigned i = 0; i < ARRAY_SIZE(admitted); i++)
        CHECK(poulsback_vertex_element(admitted[i]));
    const unsigned marks = direct;
    fetch(&c, order, low, high, &plan, &g, dummy_row);
    CHECK(direct == marks && !memcmp(&c, &before, sizeof(c)) && c.bound[ELEMENTS] == &ve &&
          !ve.u.ve.count);
    fetch(&listed, order, low, high, &same, &h, listed_row);
    CHECK(plan.count == 1 && plan.element_count == 1 && plan.coalesced == gather &&
          plan.element[0].dwords == 4 && !plan.element[0].stride);
    CHECK(plan.count == same.count && plan.element_count == same.element_count &&
          plan.coalesced == same.coalesced && plan.low == same.low &&
          plan.vertices == same.vertices && plan.row == same.row && plan.fixed == same.fixed &&
          plan.stream_bytes == same.stream_bytes && plan.upload_bytes == same.upload_bytes &&
          !memcmp(plan.element, same.element, sizeof(plan.element)));
    CHECK(plan.stream_bytes == (gather ? 0u : 16u) && plan.upload_bytes == (gather ? 16u : 0u));
    CHECK(!memcmp(&g, &h, sizeof(g)) && !memcmp(dummy_row, zero, sizeof(zero)) &&
          !memcmp(listed_row, zero, sizeof(zero)));
    CHECK(g.element_count == 1 && g.element[0].dwords == 4 && !g.element[0].stride);
    CHECK(gather ? g.element[0].handle == 90 && g.element[0].address == 0x30000000u + upload_offset
                 : g.element[0].handle == 92 && g.element[0].address == 0x50010000u);
}

/* A buffer's long index range is scanned once and kept; the next draw of it
 * takes the kept bounds. A short range is scanned without a lookup. */
static void kept_ranges(void)
{
    static uint32_t words[512];
    for (unsigned i = 0; i < 512; i++)
        words[i] = 1000u + i;
    struct poulsback_context c = {0};
    struct state raster = {.kind = RASTER};
    struct buffer resource = {.storage = {118, 0x40000000u, sizeof(words), words}};
    struct pipe_draw_info info = {
        .mode = MESA_PRIM_TRIANGLES, .instance_count = 1, .index_size = 4};
    struct pipe_draw_start_count_bias interval = {.start = 0, .count = 510};
    struct poulsback_index_plan plan, again, shorter;
    info.index.resource = &resource.base;
    c.bound[RASTER] = &raster;
    range_cache = true;
    kept_range = (struct poulsback_index_range){0};
    const unsigned lookups = range_lookups, hits = range_hits;
    CHECK(!poulsback_vertex_indices_prepare(&c, &info, &interval, &plan));
    CHECK(range_lookups == lookups + 1u && range_hits == hits && kept_range.low == 1000u &&
          kept_range.high == 1509u && plan.low == 1000u && plan.high == 1509u);
    CHECK(!poulsback_vertex_indices_prepare(&c, &info, &interval, &again));
    CHECK(range_lookups == lookups + 2u && range_hits == hits + 1u && again.low == plan.low &&
          again.high == plan.high && again.first_vertex == plan.first_vertex &&
          again.count == plan.count);
    interval.count = 3;
    CHECK(!poulsback_vertex_indices_prepare(&c, &info, &interval, &shorter));
    CHECK(range_lookups == lookups + 2u && shorter.low == 1000u && shorter.high == 1002u);
    poulsback_vertex_indices_release(&plan);
    poulsback_vertex_indices_release(&again);
    poulsback_vertex_indices_release(&shorter);
    range_cache = false;
}

static void rebased_indices(bool indexed, bool user)
{
    struct poulsback_context c = {0};
    struct state raster = {.kind = RASTER};
    const uint32_t words[3] = {65536, 65537, 65538};
    struct buffer resource = {.storage = {118, 0x40000000u, sizeof(words), words}};
    struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES,
                                  .instance_count = 1,
                                  .index_size = indexed ? 4u : 0u,
                                  .has_user_indices = user};
    if (user)
        info.index.user = words;
    else
        info.index.resource = &resource.base;
    const struct pipe_draw_start_count_bias interval = {.start = indexed ? 0u : 65536u, .count = 3};
    struct poulsback_index_plan plan;
    struct poulsback_frame_gpu_draw g = {0};
    c.bound[RASTER] = &raster;
    index_case = true;
    const unsigned streams = index_streams, sequences = index_sequences;
    CHECK(!poulsback_vertex_indices_prepare(&c, &info, &interval, &plan));
    CHECK(plan.first_vertex == 65536u && !plan.low && plan.high == 2u && plan.count == 3u);
    CHECK(!plan.direct && plan.sequence == !indexed);
    ++sequence;
    CHECK(!poulsback_vertex_indices_emit(&c, &plan, sequence, &g));
    CHECK(g.count == 3 && !g.points && !g.lines && g.index32 == indexed);
    if (indexed) {
        CHECK(index_streams == streams + 1u && index_sequences == sequences);
        CHECK(g.index_handle == 92 && g.index_address == 0x50010000u);
        CHECK(!index_stream[0] && index_stream[1] == 1 && index_stream[2] == 2);
        CHECK(words[0] == 65536u && words[1] == 65537u && words[2] == 65538u);
    } else {
        CHECK(index_streams == streams && index_sequences == sequences + 1u);
        CHECK(g.index_handle == 91 && g.index_address == 0x50000000u);
    }
    index_case = false;
    free(c.index_scratch);
}

static void rebased_elements(void)
{
    struct poulsback_context c = {0};
    struct state ve = {.kind = ELEMENTS, .u.ve.count = 1};
    struct poulsback_vertex_plan plan;
    struct poulsback_frame_gpu_draw g = {0};
    const uint32_t bytes = (65536u + 3u) * 16u;
    uint8_t *data = malloc(bytes);
    CHECK(data);
    struct buffer resource = {.storage = {119, 0x40000000u, bytes, data}};
    c.bound[ELEMENTS] = &ve;
    c.vb_count = PB_VERTEX_BUFFERS;
    c.vb[PB_VERTEX_BUFFERS - 1u].buffer.resource = &resource.base;
    ve.u.ve.element[0] = (struct pipe_vertex_element){.vertex_buffer_index = PB_VERTEX_BUFFERS - 1u,
                                                      .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                                      .src_stride = 16};
    CHECK(!prepare(&c, -3, 0, 2, 65536, NULL, &plan));
    CHECK(!plan.coalesced && !plan.stream_bytes && plan.source[0].first == 65533u * 16u);
    const unsigned marks = direct, old_uploads = uploads;
    ++sequence;
    CHECK(!poulsback_vertex_elements_emit(&c, &plan, sequence, &g));
    CHECK(direct == marks + 1u && uploads == old_uploads && g.element_count == 1);
    CHECK(g.element[0].handle == 119 && g.element[0].address == 0x40000000u + 65533u * 16u);
    CHECK(g.element[0].dwords == 4 && g.element[0].stride == 16);
    for (uint32_t index = 0; index < 3; ++index)
        CHECK(g.element[0].address + index * 16u ==
              resource.storage.gpu_va + (65533u + index) * 16u);
    free(data);
}

static void large_stride(void)
{
    struct poulsback_context c = {0};
    struct state ve = {.kind = ELEMENTS, .u.ve.count = 2};
    struct poulsback_vertex_plan plan;
    struct poulsback_frame_gpu_draw g = {0};
    const uint32_t stride = 65536u, low = 7u, vertices = 3u;
    const uint32_t bytes = (low + vertices) * stride;
    uint8_t *data = malloc(bytes);
    CHECK(data);
    for (uint32_t v = 0; v < vertices; ++v)
        for (uint32_t b = 0; b < 28; ++b)
            data[(low - 2u + v) * stride + b] = (uint8_t)(v * 29u + b);
    struct buffer resource = {.storage = {120, 0x40000000u, bytes, data}};
    c.bound[ELEMENTS] = &ve;
    c.vb_count = 1;
    c.vb[0].buffer.resource = &resource.base;
    ve.u.ve.element[0] = (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32B32_FLOAT,
                                                      .src_stride = stride};
    ve.u.ve.element[1] = (struct pipe_vertex_element){
        .src_offset = 12, .src_format = PIPE_FORMAT_R32G32B32A32_FLOAT, .src_stride = stride};
    CHECK(!prepare(&c, -2, low, low + vertices - 1u, 0, NULL, &plan));
    CHECK(!plan.coalesced && plan.stream_bytes == vertices * 28u && plan.source[0].staged &&
          plan.source[1].staged);
    vertex_stream_case = true;
    const unsigned old_streams = index_streams, marks = direct;
    ++sequence;
    CHECK(!poulsback_vertex_elements_emit(&c, &plan, sequence, &g));
    CHECK(index_streams == old_streams + 1u && direct == marks + 1u);
    CHECK(g.element_count == 2 && g.element[0].handle == 92 && g.element[0].stride == 28u &&
          g.element[0].dwords == 3 && g.element[0].address == 0x50010000u - low * 28u);
    CHECK(g.element[1].handle == 92 && g.element[1].stride == 28u && g.element[1].dwords == 4 &&
          g.element[1].address == 0x50010000u + 12u - low * 28u);
    for (uint32_t v = 0; v < vertices; ++v)
        CHECK(!memcmp((uint8_t *)index_stream + v * 28u, data + (low - 2u + v) * stride, 28u));
    vertex_stream_case = false;
    free(data);
}

static void address_bounds(void)
{
    struct poulsback_context c = {0};
    struct state ve = {.kind = ELEMENTS, .u.ve.count = 1};
    const uint32_t words[4] = {1, 2, 3, 4};
    struct buffer resource = {.storage = {121, 0x40000000u, sizeof(words), words}};
    struct poulsback_vertex_plan plan;
    c.bound[ELEMENTS] = &ve;
    c.vb_count = 1;
    c.vb[0].buffer.resource = &resource.base;
    ve.u.ve.element[0] = (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                                      .src_stride = UINT32_MAX};
    const unsigned old_uploads = uploads, marks = direct;
    CHECK(prepare(&c, INT32_MAX, UINT32_MAX - 1u, UINT32_MAX - 1u, UINT32_MAX, NULL, &plan) ==
          -EOVERFLOW);
    ve.u.ve.element[0].src_stride = 16;
    CHECK(prepare(&c, 0, 0, UINT32_MAX, 0, NULL, &plan) == -EOPNOTSUPP);
    CHECK(prepare(&c, -1, 0, 0, 0, NULL, &plan) == -EOPNOTSUPP);
    CHECK(uploads == old_uploads && direct == marks);
}

/* A bound vertex buffer without a resource (a zero-size or never-allocated VBO, legal in GL)
 * holds no byte to fetch: the draw is skipped and counted like a fetch beyond its buffer, not a
 * context stop. */
static void null_resource(void)
{
    struct poulsback_context c = {0};
    struct state ve = {.kind = ELEMENTS, .u.ve.count = 1};
    struct poulsback_vertex_plan plan;
    c.bound[ELEMENTS] = &ve;
    c.vb_count = 1;
    c.vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = false};
    ve.u.ve.element[0] = (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                                      .src_stride = 16};
    const unsigned old_fetches = fetches;
    CHECK(prepare(&c, 0, 0, 2, 0, NULL, &plan) == -EOPNOTSUPP && fetches == old_fetches);
}

static void gathered_indices(void)
{
    const uint32_t indices[6] = {0, 65536, 131072, 131072, 65536, 0};
    struct poulsback_context c = {0};
    struct state raster = {.kind = RASTER}, ve = {.kind = ELEMENTS, .u.ve.count = 1};
    struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES,
                                  .instance_count = 1,
                                  .index_size = 4,
                                  .has_user_indices = true,
                                  .index.user = indices};
    const struct pipe_draw_start_count_bias interval = {.count = 6};
    struct poulsback_index_plan whole, slice;
    struct poulsback_vertex_plan inputs;
    struct poulsback_frame_gpu_draw g = {0};
    struct u_upload_mgr uploader = {0};
    const uint32_t bytes = (131072u + 1u) * 16u;
    uint8_t *data = malloc(bytes);
    CHECK(data);
    for (uint32_t i = 0; i < 3; ++i)
        for (uint32_t b = 0; b < 16; ++b)
            data[i * 65536u * 16u + b] = (uint8_t)(i * 67u + b);
    struct buffer resource = {.storage = {122, 0x40000000u, bytes, data}};
    c.bound[RASTER] = &raster;
    c.bound[ELEMENTS] = &ve;
    c.vb_count = 1;
    c.vb[0].buffer.resource = &resource.base;
    c.row_uploader = &uploader;
    ve.u.ve.element[0] = (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                                      .src_stride = 16};
    CHECK(!poulsback_vertex_indices_prepare(&c, &info, &interval, &whole));
    CHECK(whole.canonical && !memcmp(whole.canonical, indices, sizeof(indices)));
    CHECK(!poulsback_vertex_indices_slice(&whole, 0, &slice));
    CHECK(slice.span == gather_span(slice.gather, slice.count, slice.first_vertex));
    CHECK(slice.gather == whole.canonical && slice.sequence && !slice.first_vertex &&
          slice.count == 6 && slice.high == 5 && !slice.canonical);
    CHECK(!prepare(&c, 0, slice.low, slice.high, slice.first_vertex, slice.gather, &inputs));
    CHECK(inputs.coalesced && inputs.upload_bytes == sizeof(indices) / 4u * 16u && inputs.upload &&
          !mapped);
    ++sequence; /* A flush changes sequence, not the immutable canonical list. */
    index_case = true;
    CHECK(!poulsback_vertex_indices_emit(&c, &slice, sequence, &g));
    index_case = false;
    const unsigned old_uploads = uploads, marks = direct;
    CHECK(!poulsback_vertex_elements_emit(&c, &inputs, sequence, &g));
    CHECK(uploads == old_uploads && direct == marks && !mapped);
    poulsback_vertex_elements_release(&inputs);
    CHECK(g.count == 6 && !g.index32 && g.element_count == 1 && g.element[0].stride == 16);
    for (uint32_t k = 0; k < 6; ++k)
        CHECK(!memcmp((const uint8_t *)packed.storage.cpu + upload_offset + k * 16u,
                      data + indices[k] * 16u, 16u));
    CHECK(poulsback_vertex_indices_slice(&whole, 6, &slice) == 1);
    poulsback_vertex_indices_release(&whole);
    CHECK(!whole.canonical);
    CHECK(packed.base.reference.count == 1 && !releases);
    struct pipe_resource *r = &packed.base;
    pipe_resource_reference(&r, NULL);
    CHECK(releases == 1);
    releases = 0;
    free((void *)packed.storage.cpu);
    free(data);
}

static void canonical_chunks(enum mesa_prim mode)
{
    struct poulsback_context c = {0};
    struct state raster = {.kind = RASTER};
    const bool fan = mode == MESA_PRIM_TRIANGLE_FAN, points = mode == MESA_PRIM_POINTS;
    struct pipe_draw_info info = {.mode = mode, .instance_count = 1};
    const uint32_t start = points ? 0u : 65536u, count = points ? 65537u : fan ? 70000u : 65538u;
    const struct pipe_draw_start_count_bias interval = {.start = start, .count = count};
    struct poulsback_index_plan whole, slice;
    c.bound[RASTER] = &raster;
    CHECK(!poulsback_vertex_indices_prepare(&c, &info, &interval, &whole));
    CHECK(whole.canonical && whole.count == (fan ? (count - 2u) * 3u : count));
    if (!points)
        CHECK(poulsback_vertex_indices_slice(&whole, 1, &slice) == -EINVAL);
    uint32_t offset = 0, chunks = 0, gathered = 0;
    while (!poulsback_vertex_indices_slice(&whole, offset, &slice)) {
        CHECK(slice.count && slice.count <= (points ? 65536u : 65535u) &&
              (points || !(slice.count % 3u)));
        for (uint32_t i = 0; i < slice.count; ++i) {
            const uint32_t at = offset + i;
            const uint32_t expected = fan ? start + (at % 3u ? at / 3u + at % 3u : 0u) : start + at;
            CHECK(whole.canonical[at] == expected);
        }
        struct poulsback_frame_gpu_draw g = {0};
        index_case = true;
        ++sequence;
        CHECK(!poulsback_vertex_indices_emit(&c, &slice, sequence, &g));
        index_case = false;
        CHECK(g.points == points);
        if (slice.gather) {
            ++gathered;
            CHECK(!g.index32 && slice.gather == whole.canonical + offset && !slice.low &&
                  slice.high == slice.count - 1u &&
                  slice.span == gather_span(slice.gather, slice.count, slice.first_vertex));
        } else {
            CHECK(g.index32);
            for (uint32_t i = 0; i < slice.count; ++i)
                CHECK(index_stream[i] + slice.first_vertex == whole.canonical[offset + i]);
        }
        offset += slice.count;
        ++chunks;
    }
    CHECK(offset == whole.count && chunks == (fan ? 4u : 2u));
    CHECK(gathered == (fan ? 2u : 0u));
    poulsback_vertex_indices_release(&whole);
    CHECK(!whole.canonical);
    free(c.index_scratch);
}

/* A capacity split normalizes a one-slice plan into source rows, then each
 * call halves the slices until one primitive is the slice. */
static void capacity_split(enum mesa_prim mode, uint32_t start, bool indexed)
{
    struct poulsback_context c = {0};
    struct state raster = {.kind = RASTER};
    static uint16_t indices[600];
    struct pipe_draw_info info = {.mode = mode, .instance_count = 1};
    const uint32_t count = 600;
    if (indexed) {
        for (uint32_t i = 0; i < count; ++i)
            indices[i] = (uint16_t)(start + (i * 7u) % count);
        info.index_size = 2, info.has_user_indices = true, info.index.user = indices;
    }
    const struct pipe_draw_start_count_bias interval = {.start = indexed ? 0 : start,
                                                        .count = count};
    struct poulsback_index_plan whole, slice;
    c.bound[RASTER] = &raster;
    CHECK(!poulsback_vertex_indices_prepare(&c, &info, &interval, &whole));
    CHECK(!whole.canonical);
    const uint32_t total = whole.count;
    CHECK(!poulsback_vertex_indices_split(&whole, &info));
    CHECK(whole.canonical && whole.count == total && whole.limit == total / 2u / 3u * 3u);
    for (uint32_t i = 0; i < total; ++i)
        CHECK(mode != MESA_PRIM_TRIANGLES ||
              whole.canonical[i] == (indexed ? indices[i] : start + i));
    for (uint32_t i = 0; i < total; ++i)
        CHECK(whole.canonical[i] >= start && whole.canonical[i] < start + count);
    uint32_t offset = 0, chunks = 0;
    while (!poulsback_vertex_indices_slice(&whole, offset, &slice)) {
        CHECK(slice.count && slice.count <= whole.limit && !(slice.count % 3u));
        CHECK(slice.first_vertex >= start && slice.first_vertex + slice.high < start + count);
        offset += slice.count;
        ++chunks;
    }
    CHECK(offset == total && chunks == (total + whole.limit - 1u) / whole.limit);
    unsigned splits = 1;
    while (!poulsback_vertex_indices_split(&whole, &info))
        ++splits;
    CHECK(whole.limit == 3u && splits > 2 &&
          poulsback_vertex_indices_split(&whole, &info) == -E2BIG);
    poulsback_vertex_indices_release(&whole);
    CHECK(!whole.canonical);
}

/* Both sides execute only the new byte-safe code. FAN/PV_FIRST exercises
 * typed-read conversion helpers after the unaligned source was aligned. */
static void unaligned_indices(unsigned size, bool fan, bool high)
{
    struct poulsback_context c = {0};
    struct state raster = {.kind = RASTER, .u.raster.flatshade_first = 1};
    _Alignas(4) uint8_t aligned[16] = {0}, storage[17] = {0};
    const uint32_t first = high ? 65536u : 0u;
    for (uint32_t i = 0; i < 4; ++i) {
        uint32_t value = first + i + 2u;
        memcpy(aligned + i * size, &value, size);
    }
    memcpy(storage + 1, aligned, 4u * size);
    c.bound[RASTER] = &raster;
    const struct pipe_draw_start_count_bias interval = {.start = fan ? 0u : 1u,
                                                        .count = fan ? 4u : 3u};
    uint32_t expected[6] = {0};
    for (unsigned odd = 0; odd < 2; ++odd) {
        const struct pipe_draw_info info = {.mode =
                                                fan ? MESA_PRIM_TRIANGLE_FAN : MESA_PRIM_TRIANGLES,
                                            .instance_count = 1,
                                            .index_size = size,
                                            .has_user_indices = true,
                                            .index.user = odd ? storage + 1 : aligned};
        struct poulsback_index_plan whole, slice;
        struct poulsback_frame_gpu_draw g = {0};
        CHECK(!poulsback_vertex_indices_prepare(&c, &info, &interval, &whole));
        CHECK((whole.canonical != NULL) == (odd != 0));
        CHECK(!poulsback_vertex_indices_slice(&whole, 0, &slice));
        CHECK(slice.count == (fan ? 6u : 3u) && !slice.gather && !slice.canonical);
        index_case = true;
        ++sequence;
        CHECK(!poulsback_vertex_indices_emit(&c, &slice, sequence, &g));
        index_case = false;
        for (uint32_t i = 0; i < slice.count; ++i) {
            uint32_t value = 0;
            const uint32_t bytes = g.index32 ? 4u : 2u;
            memcpy(&value, (const uint8_t *)index_stream + i * bytes, bytes);
            value += slice.first_vertex;
            if (!odd)
                expected[i] = value;
            else
                CHECK(value == expected[i]);
        }
        if (odd)
            CHECK(poulsback_vertex_indices_slice(&whole, 1, &slice) == -EINVAL);
        poulsback_vertex_indices_release(&whole);
        CHECK(!whole.canonical);
    }
    free(c.index_scratch);
}
/* A job split before a looped draw only past the job budget, whether or not it keeps depth exact
 * (a depth attachment without its F32Z scratch splits through its own store, rounded). */
static void loop_job_split(void)
{
    CHECK(poulsback_loop_job_over(100, 50, 120));  /* past the budget */
    CHECK(!poulsback_loop_job_over(100, 50, 150)); /* at the budget */
    CHECK(!poulsback_loop_job_over(0, 500, 120));  /* an empty job is never split */
    CHECK(!poulsback_loop_job_over(100, 0, 120));  /* nothing more to charge, under */
    CHECK(poulsback_loop_job_over(120, 1, 120));   /* one past, the job already full */
    CHECK(!poulsback_loop_job_over(0, UINT64_MAX / 2, 120));
    /* a mip-filtered padded volume read (at most 803 instructions, test_sgx535_fs.c), charged
     * at 11/4 of its instructions (the measured rate): the CTS's 256x256 target fits one draw's
     * budget with margin (at most 0.41 of it, a polygon pair of two such faces 0.81), 162,277
     * pixels fit and one more is refused, 1024x600 is refused; a polygon pair costs both faces;
     * a unit outside the draw's set or another form costs nothing */
    struct poulsback_fragment_texture textures[SGX535_FS_MAX_SAMPLERS] = {0};
    textures[2].form.padded_volume = SGX535_FS_VOLUME_MIP;
    textures[3].form.padded_volume = SGX535_FS_VOLUME_MAG_LINEAR;
    const uint64_t fits = poulsback_volume_mip_cost(textures, 1u << 2, 256 * 256, 803, 0);
    const uint64_t past = poulsback_volume_mip_cost(textures, 0x5u, 1024 * 600, 803, 0);
    CHECK(fits == 144719872u && !poulsback_volume_mip_refused(0, fits));
    CHECK(fits * 100u <= (uint64_t)SGX535_LOOP_BUDGET * 41u);
    CHECK(past == 1356748800u && poulsback_volume_mip_refused(0, past));
    CHECK(
        !poulsback_volume_mip_refused(0, poulsback_volume_mip_cost(textures, 4u, 162277, 803, 0)));
    CHECK(poulsback_volume_mip_refused(0, poulsback_volume_mip_cost(textures, 4u, 162278, 803, 0)));
    CHECK(poulsback_volume_mip_cost(textures, 1u << 2, 256 * 256, 803, 400) == 216809472u);
    CHECK(!poulsback_volume_mip_refused(
        0, poulsback_volume_mip_cost(textures, 4u, 256 * 256, 803, 803)));
    CHECK(!poulsback_volume_mip_cost(textures, 0x1bu, 1024 * 600, 803, 803));
    CHECK(!poulsback_volume_mip_refused(SGX535_LOOP_BUDGET + 1u, 0));
    /* the loops and the read together: a read that fits alone is refused past the budget */
    CHECK(!poulsback_volume_mip_refused(SGX535_LOOP_BUDGET - fits, fits));
    CHECK(poulsback_volume_mip_refused(SGX535_LOOP_BUDGET - fits + 1u, fits));
    CHECK(poulsback_volume_mip_refused(UINT64_MAX - fits, fits));
}
/* A program's scratch area: its address goes into the program's SA word and no other, the
 * stage, stride and bytes reach the engine, an address the word cannot reach is refused with the
 * word untouched, and the engine's refusal (-ENOSPC) is passed on. */
static void scratch_area(void)
{
    const struct poulsback_local_area local = {3, 176, 22636};
    uint32_t sa[6];
    for (unsigned k = 0; k < 6; ++k)
        sa[k] = 0xc0de0000u + k;
    local_address = 0x30001230u;
    CHECK(!poulsback_local_area_take(NULL, POULSBACK_LOCAL_VERTEX, &local, sa) &&
          local_calls == 1 && local_stage == POULSBACK_LOCAL_VERTEX && local_stride == 176 &&
          local_bytes == 22636 && sa[3] == 0x30001230u);
    CHECK(!poulsback_local_area_take(NULL, POULSBACK_LOCAL_FRAGMENT, &local, sa) &&
          local_stage == POULSBACK_LOCAL_FRAGMENT && local_calls == 2);
    for (unsigned k = 0; k < 6; ++k)
        CHECK(k == 3 || sa[k] == 0xc0de0000u + k);
    /* the area's last byte is the last the word reaches */
    local_address = UINT32_MAX - (local.bytes - 1u);
    CHECK(!poulsback_local_area_take(NULL, POULSBACK_LOCAL_VERTEX, &local, sa) &&
          sa[3] == UINT32_MAX - 22635u);
    sa[3] = 0xc0de0003u;
    local_address++;
    CHECK(poulsback_local_area_take(NULL, POULSBACK_LOCAL_VERTEX, &local, sa) == -EOVERFLOW &&
          sa[3] == 0xc0de0003u);
    local_address = UINT64_C(1) << 32;
    CHECK(poulsback_local_area_take(NULL, POULSBACK_LOCAL_FRAGMENT, &local, sa) == -EOVERFLOW &&
          sa[3] == 0xc0de0003u);
    local_error = -ENOSPC;
    CHECK(poulsback_local_area_take(NULL, POULSBACK_LOCAL_FRAGMENT, &local, sa) == -ENOSPC &&
          sa[3] == 0xc0de0003u);
    local_error = 0;
    CHECK(local_calls == 6);
}

int main(void)
{
    screen.resource_destroy = destroy;
    scratch_area();
    loop_job_split();
    fetch_ranges();
    one(8, 18, false, true);
    one(5, 18, false, false); /* five aligned strides: no pre-existing staging */
    rebased_indices(false, false);
    rebased_indices(true, false);
    rebased_indices(true, true);
    kept_ranges();
    rebased_elements();
    large_stride();
    address_bounds();
    null_resource();
    gathered_indices();
    no_inputs(false);
    no_inputs(true);
    canonical_chunks(MESA_PRIM_TRIANGLES);
    canonical_chunks(MESA_PRIM_TRIANGLE_FAN);
    canonical_chunks(MESA_PRIM_POINTS);
    capacity_split(MESA_PRIM_TRIANGLES, 0, false);
    capacity_split(MESA_PRIM_TRIANGLES, 70000, false); /* rebased sequence */
    capacity_split(MESA_PRIM_TRIANGLE_STRIP, 70000, false);
    capacity_split(MESA_PRIM_TRIANGLES, 100, true);
    unaligned_indices(2, false, false);
    unaligned_indices(2, true, false);
    unaligned_indices(4, false, false);
    unaligned_indices(4, true, false);
    unaligned_indices(4, false, true);
    unaligned_indices(4, true, true);
    for (unsigned n = 9; n <= 32; ++n) {
        spans(n, 18, false);
        spans(n, 18, true);
    }
    for (unsigned n = 9; n <= 32; n++) {
        one(n, 18, false, false);
        one(n, 18, true, false);
    }
    one(32, 65536u - 7u, false, false); /* largest admitted 16-bit index window */
    fail_upload = true;
    one(32, 18, false, false);
    fail_upload = false;
    fail_acquire = true;
    one(32, 18, false, false);
    CHECK(acquires && uploads == unmaps + 1);
    CHECK(!compiled);
    printf("poulsback-vertex-elements: %u checks\n", checks);
    return 0;
}

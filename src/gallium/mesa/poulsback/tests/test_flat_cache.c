// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The flat cache (poulsback_flat_cache): a flat draw over buffers that keep their write counts
 * repeats its verdict, canonical list and gathered rows instead of scanning, converting and
 * uploading them every time. Every draw goes through the real poulsback_vertex.c as gpu_draw takes
 * one call (prepare, flat, slice, elements prepare, indices emit, elements emit, release) with fake
 * buffers whose write counts and maps a case sets. The oracle is the draw without the cache: a
 * cached draw's plan and the bytes of its rows equal those of the same draw over the same data
 * with no write count (nothing kept), and the counts show what it did again: the reads of colour
 * rows, the stream uploads and the kept row buffers made. Checked: an indexed gathered draw (lit
 * glxgears' outward quad strip, normals differ within each quad) and equal ones (a face, one
 * normal, of few and of many rows) drawn four times: the corners scanned once, or never and without
 * an entry where few rows are all equal, the gathered rows uploaded once to the stream and then
 * kept in a buffer of their own from the second draw on; a write of the vertex or the index buffer
 * (the entry it makes stale given up), an open map of either and a user vertex pointer; each key
 * field changed alone on a cached shape (start, bias, convention, buffer offset, element layout,
 * colour inputs): computed again; colours of each size that differ in their last byte
 * alone, the second of two alone, and rows that cannot be read; from its second draw on a shape
 * inside the view volume, drawn as it was prepared, and past each of its planes; shapes past row
 * 65,535; a split plan's partial slices stream their rows; the oldest entry given up at
 * POULSBACK_FLAT_ENTRIES shapes; no reference held on the app's buffers and every row buffer the
 * cache made released.
 *
 * usage: poulsback-flat-cache */
#include "poulsback_vertex.c"

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
        }                                                                                          \
    } while (0)

struct u_upload_mgr {
    unsigned unused;
};
struct buffer {
    struct pipe_resource base;
    struct poulsback_resource_gpu storage;
    uint32_t writes;
    uint64_t serial;
    bool mapped, fresh;
};
static struct pipe_screen screen;
static uint32_t next_handle = 300;
static uint64_t serials;
static unsigned uploads, rows_made, scans, live;
static unsigned unreadable; /* 1: the CPU reads no row, 2: no position */

static struct buffer *buffer_new(size_t bytes)
{
    struct buffer *b = calloc(1, sizeof(*b));
    CHECK(b != NULL);
    b->base.screen = &screen;
    b->base.target = PIPE_BUFFER;
    b->base.width0 = (uint32_t)bytes;
    pipe_reference_init(&b->base.reference, 1);
    b->serial = ++serials;
    b->storage = (struct poulsback_resource_gpu){
        next_handle++, 0x10000000u + 0x100000u * next_handle, bytes, calloc(1, bytes ? bytes : 1)};
    live++;
    return b;
}
static void screen_destroy(struct pipe_screen *s, struct pipe_resource *r)
{
    (void)s;
    struct buffer *b = (struct buffer *)r;
    free((void *)b->storage.cpu);
    free(b);
    live--;
}
static struct pipe_resource *screen_create(struct pipe_screen *s, const struct pipe_resource *t)
{
    (void)s;
    struct buffer *b = buffer_new(t->width0);
    b->fresh = true;
    return &b->base;
}
void u_upload_alloc_ref(struct u_upload_mgr *upload, unsigned minimum, unsigned size,
                        unsigned alignment, unsigned *offset, struct pipe_resource **r, void **ptr)
{
    (void)upload, (void)minimum, (void)alignment;
    struct buffer *b = buffer_new(size);
    uploads++;
    *offset = 0;
    *r = &b->base;
    *ptr = (void *)b->storage.cpu;
}
void u_upload_unmap(struct u_upload_mgr *upload)
{
    (void)upload;
}
int poulsback_resource_buffer_borrow(struct pipe_resource *r, const void **out, size_t *bytes)
{
    const struct buffer *b = (const struct buffer *)r;
    *out = b->storage.cpu;
    *bytes = b->storage.bytes;
    return 0;
}
int poulsback_resource_buffer_get(struct pipe_resource *r, uint64_t seq,
                                  struct poulsback_resource_gpu *out)
{
    (void)seq;
    *out = ((const struct buffer *)r)->storage;
    return 0;
}
int poulsback_resource_buffer_fetch(struct pipe_resource *r, uint64_t seq, uint64_t first,
                                    uint64_t end, struct poulsback_resource_gpu *out)
{
    (void)first, (void)end;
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
/* the CPU's reads of vertex rows: the flat scan's (elements prepare fetches, it never borrows) */
int poulsback_resource_buffer_fetch_borrow(struct pipe_resource *r, uint64_t first, uint64_t end,
                                           const void **out, size_t *bytes)
{
    scans++;
    if (unreadable && (unreadable == 1 || first % 24u < 12u))
        return -EIO;
    (void)end;
    return poulsback_resource_buffer_borrow(r, out, bytes);
}
int poulsback_resource_buffer_read(struct pipe_resource *r, uint64_t seq, size_t offset,
                                   size_t bytes, struct poulsback_resource_gpu *out)
{
    (void)offset, (void)bytes;
    return poulsback_resource_buffer_get(r, seq, out);
}
bool poulsback_resource_index_range(struct pipe_resource *r, struct poulsback_index_range *range,
                                    uint32_t *writes)
{
    (void)r, (void)range;
    *writes = 0;
    return false;
}
void poulsback_resource_index_range_keep(struct pipe_resource *r,
                                         const struct poulsback_index_range *range, uint32_t writes)
{
    (void)r, (void)range, (void)writes;
}
/* the cache's view of a buffer: its write count unless a case maps it, or keeps none at all */
static bool counted = true;
#ifdef POULSBACK_FLAT_ENTRIES
bool poulsback_resource_buffer_writes(struct pipe_resource *r, uint64_t *serial, uint32_t *writes)
{
    const struct buffer *b = (const struct buffer *)r;
    *serial = b->serial, *writes = b->writes;
    return counted && !b->mapped;
}
int poulsback_resource_buffer_initial(const struct pipe_context *p, struct pipe_resource *r,
                                      void **cpu, size_t *bytes)
{
    (void)p;
    struct buffer *b = (struct buffer *)r;
    if (!b->fresh)
        return -EINVAL;
    b->fresh = false;
    b->writes++;
    rows_made++;
    *cpu = (void *)b->storage.cpu;
    *bytes = b->storage.bytes;
    return 0;
}
#endif
static uint8_t stream_cpu[1u << 20];
static uint32_t stream_at;
int poulsback_ws_render_stream(struct poulsback_ws_render *render, uint32_t bytes,
                               uint32_t alignment, void **cpu, uint64_t *address, uint32_t *handle)
{
    (void)render;
    stream_at = (stream_at + alignment - 1u) & ~(alignment - 1u);
    if (stream_at + bytes > sizeof(stream_cpu))
        stream_at = 0;
    *cpu = stream_cpu + stream_at;
    *address = 0x20000000u + stream_at;
    *handle = 77;
    stream_at += bytes;
    return 0;
}
int poulsback_ws_render_local(struct poulsback_ws_render *render, enum poulsback_local_stage stage,
                              uint32_t stride, uint32_t bytes, uint64_t *address)
{
    (void)render, (void)stage, (void)stride, (void)bytes, (void)address;
    return -ENODEV;
}
void poulsback_metrics_compiled(enum poulsback_metrics_compile what)
{
    (void)what;
}
/* Flat draws take no truncation witness: their fragment programs have no loops. */
int poulsback_ws_render_witness(struct poulsback_ws_render *render, const char *name,
                                uint32_t *address)
{
    (void)render, (void)name, (void)address;
    return -ENODEV;
}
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
    *address = 0x08000000u;
    *handle = 91;
}

/* ---- the scene: one interleaved VBO (position, normal; stride 24) and a 32-bit index buffer ---- */
#define STRIP 64u /* the rows whose normals and indices the cases change */
#define VERTS (STRIP + POULSBACK_FLAT_SCAN + 64u)
static struct buffer *vbo, *ibo;
static struct state raster = {.kind = RASTER}, elements = {.kind = ELEMENTS};
static float user_rows[VERTS][6];

static void scene(struct poulsback_context *c)
{
    vbo = buffer_new(VERTS * 24u);
    ibo = buffer_new(VERTS * 4u);
    float *v = (float *)vbo->storage.cpu;
    uint32_t *ix = (uint32_t *)ibo->storage.cpu;
    for (uint32_t i = 0; i < VERTS; i++) {
        v[6 * i] = (float)i, v[6 * i + 1] = (float)(i * 3u), v[6 * i + 2] = 0.5f;
        /* vertices 0-31: one normal (a face); 32-63: a new normal every vertex pair; the rest: a
         * face with more rows than every draw compares */
        const bool face = i < 32u || i >= STRIP;
        v[6 * i + 3] = face ? 0.0f : (float)(i / 2u);
        v[6 * i + 4] = face ? 0.0f : 1.0f;
        v[6 * i + 5] = 1.0f;
        ix[i] = i;
    }
    memcpy(user_rows, v, sizeof(user_rows));
    raster.u.raster.fill_front = raster.u.raster.fill_back = PIPE_POLYGON_MODE_FILL;
    raster.u.raster.flatshade = true;
    elements.u.ve.count = 2;
    for (unsigned i = 0; i < 2; i++) {
        elements.u.ve.element[i] = (struct pipe_vertex_element){
            .src_offset = 12u * i, .src_format = PIPE_FORMAT_R32G32B32_FLOAT, .src_stride = 24};
        elements.u.ve.components[i] = 4;
        elements.u.ve.bytes[i] = 12;
    }
    c->bound[RASTER] = &raster;
    c->bound[ELEMENTS] = &elements;
    c->row_uploader = (struct u_upload_mgr *)&screen;
    c->base.screen = &screen;
    c->vb[0] = (struct pipe_vertex_buffer){.buffer.resource = &vbo->base};
    c->vb_count = 1;
}

/* What one draw gave the GPU: its plan's form and, for coalesced rows, their bytes. */
struct outcome {
    int result;
    uint32_t count, size, low, high, provoking;
    bool direct, sequence, canonical, coalesced;
    uint8_t rows[VERTS * 6u * 32u];
    uint32_t row_bytes;
};

/* the draws' colour inputs and whether a draw's plan is split (a capacity miss) */
static bool split;
static uint32_t flat_inputs = 2u;

/* One draw of START, COUNT indices (BIAS) of MODE as gpu_draw takes it; ARRAYS draws without
 * indices. */
static void draw(struct poulsback_context *c, enum mesa_prim mode, uint32_t start, uint32_t count,
                 int32_t bias, bool arrays, struct outcome *o)
{
    const struct pipe_draw_info info = {.mode = mode,
                                        .index_size = arrays ? 0 : 4,
                                        .instance_count = 1,
                                        .index.resource = arrays ? NULL : &ibo->base};
    const struct pipe_draw_start_count_bias d = {start, count, bias};
    const unsigned per = mesa_vertices_per_prim(u_reduced_prim(mode));
    struct poulsback_index_plan indices = {0};
    memset(o, 0, sizeof(*o));
    int result = poulsback_vertex_indices_prepare(c, &info, &d, &indices);
    if (!result || result == -E2BIG) {
        const int f = poulsback_vertex_indices_flat(c, &info, &d, &indices, flat_inputs);
        result = f ? f : result;
    }
    if (!result && split)
        result = poulsback_vertex_indices_split(&indices, &info);
    struct poulsback_index_plan slice = {0};
    if (!result)
        result = poulsback_vertex_indices_slice(&indices, 0, &slice);
    if (!result) {
        struct poulsback_vertex_plan inputs;
        struct poulsback_frame_gpu_draw g;
        memset(&g, 0, sizeof(g));
        c->buffers_in_parts = &in_parts;
        result = poulsback_vertex_elements_prepare(c, arrays ? 0 : bias, slice.low, slice.high,
                                                   slice.first_vertex, slice.gather, slice.span,
                                                   slice.provoking, per,
#ifdef POULSBACK_FLAT_ENTRIES
                                                   slice.flat,
#endif
                                                   &inputs);
        if (!result) {
            poulsback_vertex_indices_list(&slice, &g);
            result = poulsback_vertex_indices_emit(c, &slice, 1, &g);
            if (!result)
                result = poulsback_vertex_elements_emit(c, &inputs, 1, &g);
            o->coalesced = inputs.coalesced;
            if (inputs.coalesced && inputs.upload) {
                const struct buffer *b = (const struct buffer *)inputs.upload;
                o->row_bytes = (uint32_t)inputs.upload_bytes;
                CHECK(o->row_bytes <= sizeof(o->rows));
                memcpy(o->rows, (const uint8_t *)b->storage.cpu + inputs.upload_offset,
                       MIN2(o->row_bytes, sizeof(o->rows)));
            }
            poulsback_vertex_elements_release(&inputs);
        }
    }
    o->result = result, o->count = slice.count, o->size = slice.size, o->low = slice.low;
    o->high = slice.high, o->provoking = slice.provoking, o->direct = slice.direct;
    o->sequence = slice.sequence, o->canonical = indices.canonical != NULL;
    poulsback_vertex_indices_release(&indices);
}
static bool same(const struct outcome *a, const struct outcome *b)
{
    return a->result == b->result && a->count == b->count && a->size == b->size &&
           a->low == b->low && a->high == b->high && a->provoking == b->provoking &&
           a->direct == b->direct && a->sequence == b->sequence && a->canonical == b->canonical &&
           a->coalesced == b->coalesced && a->row_bytes == b->row_bytes &&
           !memcmp(a->rows, b->rows, a->row_bytes);
}
/* The draw with nothing kept: the oracle. */
static void reference(struct poulsback_context *c, enum mesa_prim mode, uint32_t start,
                      uint32_t count, int32_t bias, bool arrays, struct outcome *o)
{
    counted = false;
    draw(c, mode, start, count, bias, arrays, o);
    counted = true;
}
static void release_cache(struct poulsback_context *c)
{
#ifdef POULSBACK_FLAT_ENTRIES
    poulsback_vertex_flat_release(c->flat);
    free(c->flat);
    c->flat = NULL;
#else
    (void)c;
#endif
}

static struct outcome want, got;

/* The times one draw reads the colour rows: up to POULSBACK_FLAT_SCAN rows it compares them all,
 * and when they differ it reads them again corner by corner, unless the shape's verdict is kept. */
static unsigned reads(uint32_t count, bool gathered, bool kept)
{
    return (count <= POULSBACK_FLAT_SCAN) + ((gathered || count > POULSBACK_FLAT_SCAN) && !kept);
}
static uint32_t entries(const struct poulsback_context *c)
{
    return c->flat ? c->flat->count : 0;
}
static unsigned kept_lists(const struct poulsback_context *c)
{
    unsigned n = 0;
    for (uint32_t i = 0; i < entries(c); i++)
        n += c->flat->entry[i].canonical != NULL;
    return n;
}

/* A shape drawn four times: its corners scanned once, its gathered rows streamed once, then kept. A
 * face of few rows makes no entry. */
static void repeated(struct poulsback_context *c, uint32_t start, uint32_t count, bool gathered,
                     bool arrays)
{
    reference(c, MESA_PRIM_QUAD_STRIP, start, count, 0, arrays, &want);
    CHECK(!want.result && (want.provoking != 0) == gathered);
    const unsigned scans0 = scans, uploads0 = uploads, made0 = rows_made, entries0 = entries(c);
    const unsigned lists0 = kept_lists(c);
    for (unsigned k = 0; k < 4; k++) {
        draw(c, MESA_PRIM_QUAD_STRIP, start, count, 0, arrays, &got);
        CHECK(same(&got, &want));
    }
    CHECK(scans - scans0 == reads(count, gathered, false) + 3u * reads(count, gathered, true));
    CHECK(entries(c) - entries0 == (gathered || count > POULSBACK_FLAT_SCAN ? 1u : 0u));
    CHECK(uploads - uploads0 == (gathered ? 1u : 0u));
    CHECK(rows_made - made0 == (gathered ? 1u : 0u));
    CHECK(kept_lists(c) - lists0 == (gathered ? 1u : 0u));
}
/* After CHANGE, the shape is computed again from the new bytes: it equals the oracle. */
static void changed(struct poulsback_context *c, uint32_t start, uint32_t count, int32_t bias)
{
    const unsigned scans0 = scans;
    reference(c, MESA_PRIM_QUAD_STRIP, start, count, bias, false, &want);
    draw(c, MESA_PRIM_QUAD_STRIP, start, count, bias, false, &got);
    CHECK(same(&got, &want));
    /* the oracle's and the draw's own */
    CHECK(scans - scans0 == 2u * reads(count, want.provoking != 0, false));
}

/* The same gathered shape again: its corners from the cache, equal to the oracle drawn last. */
static void hit(struct poulsback_context *c, uint32_t start, uint32_t count, int32_t bias)
{
    const unsigned scans0 = scans;
    draw(c, MESA_PRIM_QUAD_STRIP, start, count, bias, false, &got);
    CHECK(same(&got, &want));
    CHECK(scans - scans0 == reads(count, true, true));
}
/* No entry names the vertex or index buffer at an older write count (flat_insert gave them up). */
static void none_stale(struct poulsback_context *c)
{
#ifdef POULSBACK_FLAT_ENTRIES
    for (uint32_t i = 0; c->flat && i < c->flat->count; i++) {
        const struct poulsback_flat_key *k = &c->flat->entry[i].key;
        CHECK(k->index_serial != ibo->serial || k->index_writes == ibo->writes);
        for (uint32_t b = 0; b < k->buffers; b++)
            CHECK(k->buffer[b].serial != vbo->serial || k->buffer[b].writes == vbo->writes);
    }
#else
    (void)c;
#endif
}
/* Colours of 4 to 16 bytes that end at a row's last byte: a face of few rows and one of many, all
 * equal and then with that byte of one row changed. */
static void last_byte(struct poulsback_context *c)
{
    static const struct {
        enum pipe_format format;
        uint8_t bytes;
    } colour[] = {{PIPE_FORMAT_R8G8B8A8_UNORM, 4},
                  {PIPE_FORMAT_R16G16B16A16_UNORM, 8},
                  {PIPE_FORMAT_R32G32B32_FLOAT, 12},
                  {PIPE_FORMAT_R32G32B32A32_FLOAT, 16}};
    static const uint32_t start[2] = {0, STRIP}, count[2] = {32, POULSBACK_FLAT_SCAN + 64u};
    const struct pipe_vertex_element element = elements.u.ve.element[1];
    const uint8_t bytes = elements.u.ve.bytes[1];
    for (unsigned k = 0; k < 8; k++) {
        const unsigned size = colour[k / 2].bytes, many = k & 1u;
        uint8_t *last = (uint8_t *)vbo->storage.cpu + (start[many] + 9u) * 24u + 23u;
        elements.u.ve.element[1].src_format = colour[k / 2].format;
        elements.u.ve.element[1].src_offset = 24u - size;
        elements.u.ve.bytes[1] = (uint8_t)size;
        for (unsigned differ = 0; differ < 2; differ++) {
            *last ^= differ;
            vbo->writes++;
            draw(c, MESA_PRIM_QUAD_STRIP, start[many], count[many], 0, false, &got);
            CHECK(!got.result && got.provoking == (differ ? 2u : 0u));
            *last ^= differ;
        }
    }
    vbo->writes++;
    elements.u.ve.element[1] = element;
    elements.u.ve.bytes[1] = bytes;
}

/* Two colour inputs, the normal's first float and its other two: the last one alone differs. */
static void second_colour(struct poulsback_context *c)
{
    const struct state old = elements;
    float *v = (float *)vbo->storage.cpu;
    elements.u.ve.count = 3;
    elements.u.ve.element[1].src_format = PIPE_FORMAT_R32_FLOAT;
    elements.u.ve.element[2] = elements.u.ve.element[1];
    elements.u.ve.element[2].src_format = PIPE_FORMAT_R32G32_FLOAT;
    elements.u.ve.element[2].src_offset = 16;
    elements.u.ve.components[2] = 4;
    elements.u.ve.bytes[1] = 4, elements.u.ve.bytes[2] = 8;
    flat_inputs = 6u;
    for (unsigned many = 0; many < 2; many++)
        for (unsigned differ = 0; differ < 2; differ++) {
            const uint32_t start = many ? STRIP : 0, count = many ? POULSBACK_FLAT_SCAN + 64u : 32u;
            v[6 * (start + 9u) + 5] = differ ? 2.0f : 1.0f;
            vbo->writes++;
            draw(c, MESA_PRIM_QUAD_STRIP, start, count, 0, true, &got);
            CHECK(!got.result && got.provoking == (differ ? 6u : 0u));
            v[6 * (start + 9u) + 5] = 1.0f;
        }
    vbo->writes++;
    flat_inputs = 2u;
    elements = old;
}

/* The 65th row leaves the verdict to the cache, and rows that the CPU cannot read are not equal. */
static void few_rows(struct poulsback_context *c)
{
    release_cache(c);
    draw(c, MESA_PRIM_TRIANGLE_STRIP, STRIP, POULSBACK_FLAT_SCAN, 0, true, &got);
    CHECK(!got.provoking && !entries(c));
    draw(c, MESA_PRIM_TRIANGLE_STRIP, STRIP, POULSBACK_FLAT_SCAN + 1u, 0, true, &got);
    CHECK(!got.provoking && entries(c) == 1u);
    /* a list of fewer corners than there are rows between them reads less than they do */
    struct poulsback_index_plan sparse = {.count = 9, .high = 8};
    CHECK(rows_equal(c, &sparse, 2u, 0));
    sparse.count = 8;
    CHECK(!rows_equal(c, &sparse, 2u, 0));
    /* the first gathered draw keeps no list yet */
    draw(c, MESA_PRIM_QUAD_STRIP, 32, 32, 0, true, &got);
    CHECK(got.provoking && entries(c) == 2u && !c->flat->entry[1].canonical);
    release_cache(c);
    unreadable = 1;
    struct poulsback_index_plan plan = {0};
    const struct pipe_draw_info info = {.mode = MESA_PRIM_QUAD_STRIP, .instance_count = 1};
    const struct pipe_draw_start_count_bias d = {0, 32, 0};
    CHECK(!poulsback_vertex_indices_prepare(c, &info, &d, &plan) &&
          !poulsback_vertex_indices_flat(c, &info, &d, &plan, 2u) && plan.provoking);
    poulsback_vertex_indices_release(&plan);
    unreadable = 0;
    release_cache(c);
}

/* A triangle that the clipper leaves whole takes FLATSHADE's colour: from its second draw on a shape
 * inside every plane of the view volume is drawn as without colour inputs, one that touches a plane
 * as the oracle, which knows no matrix; so are a first draw and one with nothing kept. */
static struct state vertex = {.kind = VS};
static float matrix[16]; /* CB0: rows of four */
static void view(struct poulsback_context *c, bool known)
{
    static struct poulsback_vertex_shader vs;
    vs.position_input = known ? 0 : -1;
    for (uint32_t k = 0; k < 20; k++)
        vs.position_matrix[k / 5][k % 5] =
            k % 5 < 4 ? (struct sgx535_vertex_constant){SGX535_VERTEX_WORD, k / 5 * 4 + k % 5}
                      : (struct sgx535_vertex_constant){SGX535_VERTEX_LITERAL, 0};
    vertex.u.vs.gpu = &vs;
    c->bound[VS] = &vertex;
    c->constant[0].data = (void *)matrix;
    c->constant[0].bytes = sizeof(matrix);
}
static void placed(struct poulsback_context *c, enum mesa_prim mode, bool inside, const char *what)
{
    static struct outcome gathered, cold, first;
    view(c, false);
    reference(c, mode, 32, 32, 0, false, &gathered);
    if (inside)
        flat_inputs = 0;
    reference(c, mode, 32, 32, 0, false, &want);
    flat_inputs = 2u;
    view(c, true);
    reference(c, mode, 32, 32, 0, false, &cold);
    ibo->writes++; /* the shape's entry goes */
    draw(c, mode, 32, 32, 0, false, &first);
    draw(c, mode, 32, 32, 0, false, &got);
    if (want.result || (want.provoking != 0) == inside || !gathered.provoking ||
        !same(&cold, &gathered) || !same(&first, &gathered) || !same(&got, &want)) {
        failures++;
        fprintf(stderr, "a shape %s\n", what);
    }
    checks++;
}
/* Whether the shape needs the split program when its colours read the inputs SHARED, known at every
 * draw of it, kept or not; its positions are read once. */
static bool needs_split(struct poulsback_context *c, enum mesa_prim mode, uint32_t shared)
{
    const struct pipe_draw_info info = {
        .mode = mode, .index_size = 4, .instance_count = 1, .index.resource = &ibo->base};
    const struct pipe_draw_start_count_bias d = {32, 32, 0};
    struct poulsback_flat_entry *entry;
    if (!poulsback_vertex_inputs_moving(c, shared))
        return false;
    counted = false;
    const bool cold = poulsback_vertex_draw_cut(c, &info, &d, shared, &entry);
    CHECK(!entry);
    counted = true;
    ibo->writes++;
    CHECK(poulsback_vertex_draw_cut(c, &info, &d, shared, &entry) == cold && entry);
    const unsigned scans0 = scans;
    CHECK(poulsback_vertex_draw_cut(c, &info, &d, shared, &entry) == cold && scans == scans0);
    return cold;
}
static void clipped(struct poulsback_context *c)
{
    static const float inside[16] = {1.0f / 256, 0, 0, 0, 0, 1.0f / 256, 0, 0,
                                     0,          0, 1, 0, 0, 0,          0, 1};
    float *v = (float *)vbo->storage.cpu;
    release_cache(c);
    memcpy(matrix, inside, sizeof(matrix));
    placed(c, MESA_PRIM_QUAD_STRIP, true, "inside the volume");
    CHECK(entries(c) == 1u && c->flat->entry[0].provoking && !c->flat->entry[0].canonical);
    /* its bounds are kept: the draw compares the colours and reads no position */
    const unsigned scans0 = scans, uploads0 = uploads;
    draw(c, MESA_PRIM_QUAD_STRIP, 32, 32, 0, false, &got);
    CHECK(same(&got, &want) && scans - scans0 == 1u && uploads == uploads0);
    CHECK(!needs_split(c, MESA_PRIM_QUAD_STRIP, 1u) && needs_split(c, MESA_PRIM_LINE_STRIP, 1u));
    elements.u.ve.element[0].src_stride = 0; /* a current value */
    CHECK(!needs_split(c, MESA_PRIM_LINE_STRIP, 1u));
    elements.u.ve.element[0].src_stride = 24;
    /* the same rows under another matrix, past each plane in turn and exactly on one */
    static const float past[6] = {-1.2f, 0.99f, -1.5f, 0.99f, -1.6f, 0.6f};
    for (unsigned plane = 0; plane < 6; plane++) {
        matrix[plane / 2u * 4u + 3u] = past[plane];
        placed(c, MESA_PRIM_QUAD_STRIP, false, "past a plane");
        CHECK(needs_split(c, MESA_PRIM_QUAD_STRIP, 1u));
        memcpy(matrix, inside, sizeof(matrix));
        placed(c, MESA_PRIM_QUAD_STRIP, true, "back inside");
    }
    matrix[11] = 0.5f; /* z = w */
    placed(c, MESA_PRIM_QUAD_STRIP, false, "on the far plane");
    memcpy(matrix, inside, sizeof(matrix));
    matrix[15] = -1.0f;
    placed(c, MESA_PRIM_QUAD_STRIP, false, "behind the eye");
    matrix[15] = NAN;
    placed(c, MESA_PRIM_QUAD_STRIP, false, "nowhere");
    memcpy(matrix, inside, sizeof(matrix));
    placed(c, MESA_PRIM_LINE_STRIP, false, "of lines");
    raster.u.raster.clip_plane_enable = 1;
    placed(c, MESA_PRIM_QUAD_STRIP, false, "a user plane may cut");
    raster.u.raster.clip_plane_enable = 0;
    view(c, true);
    c->constant[0].bytes = 60;
    for (unsigned k = 0; k < 2; k++)
        draw(c, MESA_PRIM_QUAD_STRIP, 32, 32, 0, false, &got);
    CHECK(!got.result && got.provoking); /* a matrix past the bound constants */
    /* a written position moves the bounds */
    const float x = v[6 * 40];
    v[6 * 40] = 300.0f;
    vbo->writes++;
    placed(c, MESA_PRIM_QUAD_STRIP, false, "with one row moved out");
    v[6 * 40] = NAN;
    vbo->writes++;
    placed(c, MESA_PRIM_QUAD_STRIP, false, "with a NaN");
    v[6 * 40] = x;
    vbo->writes++;
    placed(c, MESA_PRIM_QUAD_STRIP, true, "with the row back");
    elements.u.ve.element[0].src_format = PIPE_FORMAT_R16G16B16A16_SNORM;
    placed(c, MESA_PRIM_QUAD_STRIP, false, "of positions the CPU does not read");
    elements.u.ve.element[0].src_format = PIPE_FORMAT_R32G32B32_FLOAT;
    c->bound[VS] = NULL;
    release_cache(c);
}

/* Positions that the CPU cannot read are not inside; bounds belong to one position input; a shape
 * whose rows outnumber its corners has none. */
static void unknown(struct poulsback_context *c)
{
    release_cache(c);
    memset(matrix, 0, sizeof(matrix));
    matrix[0] = matrix[5] = 1.0f / 256, matrix[10] = matrix[15] = 1.0f;
    view(c, true);
    unreadable = 2;
    placed(c, MESA_PRIM_QUAD_STRIP, false, "whose positions cannot be read");
    unreadable = 0;
    placed(c, MESA_PRIM_QUAD_STRIP, true, "whose positions can");

    /* the same entry under a program that takes its position from the normals, all outside */
    struct poulsback_vertex_shader *vs = vertex.u.vs.gpu;
    vs->position_input = 1;
    draw(c, MESA_PRIM_QUAD_STRIP, 32, 32, 0, false, &got);
    CHECK(!got.result && got.provoking);
    vs->position_input = 0;
    draw(c, MESA_PRIM_QUAD_STRIP, 32, 32, 0, false, &got);
    CHECK(!got.result && !got.provoking);

    /* two triangles over 32 rows, then over 6 */
    uint32_t *ix = (uint32_t *)ibo->storage.cpu, kept[6];
    memcpy(kept, ix, sizeof(kept));
    for (unsigned dense = 0; dense < 2; dense++) {
        for (uint32_t k = 0; k < 6; k++)
            ix[k] = 32u + (dense ? k : k * 6u);
        ibo->writes++;
        for (unsigned k = 0; k < 2; k++)
            draw(c, MESA_PRIM_TRIANGLES, 0, 6, 0, false, &got);
        CHECK(!got.result && (got.provoking == 0) == dense);
    }
    memcpy(ix, kept, sizeof(kept));
    ibo->writes++;

    c->bound[VS] = NULL;
    release_cache(c);
}

/* Shapes past row 65,535, by an array's start or an index bias: every row that is read is the
 * shape's own. The other rows contradict it: outside, and of other colours than it has. */
static void far_rows(struct poulsback_context *c)
{
    enum { FAR = 65600u, ROWS = FAR + 32u };
    struct buffer *b = buffer_new(ROWS * 24u);
    float *v = (float *)b->storage.cpu;
    uint32_t *ix = (uint32_t *)ibo->storage.cpu, old[32];
    memcpy(old, ix, sizeof(old));
    for (uint32_t k = 0; k < 32; k++)
        ix[k] = k;
    c->vb[0].buffer.resource = &b->base;
    memset(matrix, 0, sizeof(matrix));
    matrix[0] = matrix[5] = matrix[10] = matrix[15] = 1.0f;
    view(c, true);
    /* of one colour; inside; its last row outside; its first */
    for (unsigned shape = 0; shape < 4; shape++)
        for (unsigned biased = 0; biased < 2; biased++) {
            for (uint32_t i = 0; i < ROWS; i++) {
                const bool own = i >= FAR;
                const bool out =
                    own ? (shape == 2 && i == ROWS - 1u) || (shape == 3 && i == FAR) : shape < 2;
                v[6 * i] = out ? 1.5f : 0.5f, v[6 * i + 1] = 0.25f, v[6 * i + 2] = 0.0f;
                v[6 * i + 3] = (own ? shape != 0 : shape < 2) ? (float)(i % 5u) : 0.0f;
                v[6 * i + 4] = 0.0f, v[6 * i + 5] = 1.0f;
            }
            b->writes++, ibo->writes++;
            for (unsigned k = 0; k < 2; k++) {
                draw(c, MESA_PRIM_QUAD_STRIP, biased ? 0 : FAR, 32, biased ? (int32_t)FAR : 0,
                     !biased, &got);
                CHECK(!got.result && (got.provoking != 0) == (shape > 1 || (shape && !k)));
            }
        }
    c->bound[VS] = NULL;
    c->vb[0].buffer.resource = &vbo->base;
    memcpy(ix, old, sizeof(old));
    ibo->writes++;
    release_cache(c);
    screen_destroy(&screen, &b->base);
}

/* bounds_inside where one of its parts alone decides. */
static void limits(struct poulsback_context *c)
{
    static float rows[4][4];
    const struct pipe_vertex_element xy = {.src_format = PIPE_FORMAT_R32G32_FLOAT,
                                           .src_stride = 16};
    struct poulsback_flat_bounds b;
    float m[4][5] = {{0}};
    c->vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = rows};
    /* the margin: 1 / 64 from the plane, then 1 / 4096, whose sum of sizes is 2 */
    rows[0][0] = 1.0f, rows[1][0] = -1.0f, rows[2][1] = 1.0f, rows[3][1] = -1.0f;
    CHECK(rows_bounds(c, &xy, 0, 3, &b) && b.radius == 1.0f);
    m[3][4] = 1.0f, m[0][0] = 1.0f - 1.0f / 64;
    CHECK(bounds_inside(m, &b));
    m[0][0] = 1.0f - 1.0f / 4096;
    CHECK(!bounds_inside(m, &b));
    /* a turned square: the box's corners are out; the constant w adds nothing to the ball */
    m[0][0] = m[0][1] = m[1][0] = 0.6f, m[1][1] = -0.6f;
    m[3][4] = 0.0f, m[3][3] = 1.0f;
    CHECK(bounds_inside(m, &b));
    m[0][0] = m[0][1] = 0.75f;
    CHECK(!bounds_inside(m, &b));
    /* rows so near each other that their squares are lost: the ball holds nothing, the box them */
    for (unsigned k = 0; k < 4; k++)
        rows[k][0] *= 1e-24f, rows[k][1] *= 1e-24f;
    CHECK(rows_bounds(c, &xy, 0, 3, &b) && b.radius == INFINITY);
    m[0][0] = m[0][1] = m[1][0] = 1e24f, m[1][1] = -1e24f;
    CHECK(!bounds_inside(m, &b));
    m[0][0] = m[0][1] = m[1][0] = 0.4e24f, m[1][1] = -0.4e24f;
    CHECK(bounds_inside(m, &b));
    memset(rows, 0, sizeof(rows));
    CHECK(rows_bounds(c, &xy, 0, 3, &b) && b.radius == 0.0f);
    /* overflow: an infinite term, and rows whose sum is infinite */
    m[0][0] = INFINITY;
    CHECK(!bounds_inside(m, &b));
    for (unsigned k = 0; k < 4; k++)
        rows[k][0] = 3e38f;
    CHECK(rows_bounds(c, &xy, 0, 3, &b));
    memset(m, 0, sizeof(m));
    m[3][4] = 1.0f, m[0][0] = 1e-38f; /* x = 3 */
    CHECK(!bounds_inside(m, &b));
    memset(m, 0, sizeof(m));
    m[3][4] = -4.0f, m[3][0] = 1e-38f; /* w = -1, but for an infinite sum of the box's sides */
    CHECK(!bounds_inside(m, &b));
    /* each component counts, in the box and in the ball; one that the format lacks does not */
    static const enum pipe_format format[] = {PIPE_FORMAT_R32G32_FLOAT, PIPE_FORMAT_R32G32B32_FLOAT,
                                              PIPE_FORMAT_R32G32B32A32_FLOAT};
    for (unsigned k = 0; k < 12; k++) {
        const struct pipe_vertex_element some = {.src_format = format[k / 4], .src_stride = 16};
        const bool has = k % 4 < k / 4 + 2;
        const float lacking = k % 4 == 3 ? 1.0f : 0.0f;
        memset(rows, 0, sizeof(rows));
        rows[1][k % 4] = 3.0f, rows[3][k % 4] = -1.0f;
        CHECK(rows_bounds(c, &some, 0, 3, &b) && b.radius == (has ? 2.0f : 0.0f) &&
              b.low[k % 4] == (has ? -1.0f : lacking) && b.high[k % 4] == (has ? 3.0f : lacking));
    }
    c->vb[0] = (struct pipe_vertex_buffer){.buffer.resource = &vbo->base};
}

/* The bounds of random rows (few, so that both the box and the ball decide) against the rows
 * themselves in double: never inside with a row on or past a plane, and inside when the whole box
 * is. */
static void bounds(struct poulsback_context *c)
{
    uint32_t seed = 1;
#define RANDOM(scale)                                                                              \
    ((float)((int32_t)(seed = seed * 1664525u + 1013904223u) >> 8) * (1.0f / 8388608.0f) * (scale))
    static float rows[8][4];
    const struct pipe_vertex_element element = {.src_format = PIPE_FORMAT_R32G32B32A32_FLOAT,
                                                .src_stride = 16};
    unsigned in = 0, ball = 0;
    c->vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = rows};
    for (unsigned n = 0; n < 200000; n++) {
        float m[4][5];
        struct poulsback_flat_bounds b;
        for (unsigned k = 0; k < 20; k++)
            m[k / 5][k % 5] = RANDOM(k < 15 ? 1.0f : 0.5f);
        m[3][4] = 2.0f + RANDOM(2.0f);
        /* rows on a ring in x and y, z and w small or 0 */
        for (unsigned k = 0; k < 8; k++) {
            const float angle = RANDOM(3.2f), r = RANDOM(0.2f);
            rows[k][0] = cosf(angle) + r, rows[k][1] = sinf(angle), rows[k][2] = r;
            rows[k][3] = n & 1u ? 1.0f : r;
        }
        CHECK(rows_bounds(c, &element, 0, 7, &b));
        double least = INFINITY, corners = INFINITY;
        for (unsigned v = 0; v < 24; v++) {
            double clip[4];
            for (unsigned r = 0; r < 4; r++) {
                clip[r] = m[r][4];
                for (unsigned k = 0; k < 4; k++)
                    clip[r] += (double)m[r][k] * (v < 8                ? rows[v][k]
                                                  : (v - 8u) >> k & 1u ? b.high[k]
                                                                       : b.low[k]);
            }
            double *to = v < 8 ? &least : &corners;
            for (unsigned a = 0; a < 3; a++)
                *to = MIN2(*to, clip[3] - fabs(clip[a]));
        }
        const bool inside = bounds_inside(m, &b);
        in += inside, ball += inside && corners < 0.0;
        if (inside ? least <= 0.0 : corners > 0.05)
            CHECK(!"the bounds agree with the rows");
    }
    CHECK(in > 1000u && in < 199000u && ball > 100u);
    c->vb[0] = (struct pipe_vertex_buffer){.buffer.resource = &vbo->base};
#undef RANDOM
}

int main(void)
{
    struct poulsback_context *c = calloc(1, sizeof(*c));
    screen.resource_destroy = screen_destroy;
    screen.resource_create = screen_create;
    scene(c);
    const unsigned live0 = live;

    /* indexed: a gathered quad strip (normals differ within each quad) and an equal one */
    repeated(c, 32, 32, true, false);
    repeated(c, 0, 32, false, false);
    repeated(c, STRIP, POULSBACK_FLAT_SCAN + 64u, false, false);
    /* arrays: the same shapes without indices */
    repeated(c, 32, 32, true, true);
    repeated(c, 0, 32, false, true);
    repeated(c, STRIP, POULSBACK_FLAT_SCAN + 64u, false, true);

    /* a write of the vertex buffer: new bytes, computed again (now a face: equal) */
    float *v = (float *)vbo->storage.cpu;
    for (uint32_t i = 32; i < STRIP; i++)
        v[6 * i + 3] = 0.0f, v[6 * i + 4] = 0.0f;
    vbo->writes++;
    changed(c, 32, 32, 0);
    CHECK(want.provoking == 0);
    changed(c, STRIP, POULSBACK_FLAT_SCAN + 64u, 0); /* a miss gives up the stale entries */
    none_stale(c);
    for (uint32_t i = 32; i < STRIP; i++)
        v[6 * i + 3] = (float)(i / 2u), v[6 * i + 4] = 1.0f;
    vbo->writes++;
    changed(c, 32, 32, 0);
    CHECK(want.provoking != 0);
    /* a write of the index buffer: the strip runs backwards */
    uint32_t *ix = (uint32_t *)ibo->storage.cpu;
    for (uint32_t i = 32; i < STRIP; i++)
        ix[i] = 32u + (STRIP - 1u - i);
    ibo->writes++;
    changed(c, 32, 32, 0);
    none_stale(c);

    /* each key field changed alone on a cached shape: computed again, and the shape still kept */
    changed(c, 32, 28, 0);
    hit(c, 32, 28, 0);
    changed(c, 34, 28, 0);                  /* start */
    changed(c, 32, 28, -2);                 /* bias */
    raster.u.raster.flatshade_first = true; /* convention */
    changed(c, 32, 28, 0);
    raster.u.raster.flatshade_first = false;
    c->vb[0].buffer_offset = 24; /* buffer offset: one row on */
    changed(c, 32, 28, 0);
    c->vb[0].buffer_offset = 0;
    elements.u.ve.element[1].src_offset =
        0; /* element layout: the colour input reads the position */
    changed(c, 32, 28, 0);
    elements.u.ve.element[1].src_offset = 12;
    flat_inputs = 3u; /* colour inputs: the position too */
    changed(c, 32, 28, 0);
    flat_inputs = 2u;
    reference(c, MESA_PRIM_QUAD_STRIP, 32, 28, 0, false, &want);
    hit(c, 32, 28, 0);

    /* a split plan (a capacity miss): its partial slices stream their rows, none kept or reused */
    split = true;
    reference(c, MESA_PRIM_QUAD_STRIP, 32, 32, 0, false, &want);
    CHECK(want.count && want.provoking);
    unsigned uploads1 = uploads, made1 = rows_made;
    for (unsigned k = 0; k < 2; k++) {
        draw(c, MESA_PRIM_QUAD_STRIP, 32, 32, 0, false, &got);
        CHECK(same(&got, &want));
    }
    CHECK(uploads - uploads1 == 2u && rows_made == made1);
    split = false;

    /* an open map: nothing kept or taken while it lasts */
    vbo->mapped = true;
    unsigned scans0 = scans, uploads0 = uploads;
    for (unsigned k = 0; k < 3; k++) {
        draw(c, MESA_PRIM_QUAD_STRIP, 32, 32, 0, false, &got);
        CHECK(!got.result && got.provoking);
    }
    CHECK(scans - scans0 == 3u * reads(32, true, false) && uploads - uploads0 == 3u);
    vbo->mapped = false;
    ibo->mapped = true;
    scans0 = scans;
    for (unsigned k = 0; k < 3; k++)
        draw(c, MESA_PRIM_QUAD_STRIP, 32, 32, 0, false, &got);
    CHECK(scans - scans0 == 3u * reads(32, true, false));
    ibo->mapped = false;

    /* a user vertex pointer keeps no write count: drawn as without the cache, nothing kept */
    c->vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = user_rows};
    reference(c, MESA_PRIM_QUAD_STRIP, 32, 32, 0, true, &want);
#ifdef POULSBACK_FLAT_ENTRIES
    const uint32_t kept = c->flat ? c->flat->count : 0;
#endif
    uploads0 = uploads;
    for (unsigned k = 0; k < 3; k++) {
        draw(c, MESA_PRIM_QUAD_STRIP, 32, 32, 0, true, &got);
        CHECK(same(&got, &want));
    }
    CHECK(uploads - uploads0 == 3u);
#ifdef POULSBACK_FLAT_ENTRIES
    CHECK((c->flat ? c->flat->count : 0) == kept);
#endif
    c->vb[0] = (struct pipe_vertex_buffer){.buffer.resource = &vbo->base};

    last_byte(c);
    second_colour(c);
    few_rows(c);
    clipped(c);
    unknown(c);
    far_rows(c);
    limits(c);
    bounds(c);

#ifdef POULSBACK_FLAT_ENTRIES
    /* the oldest shape goes when a new one finds the cache full */
    release_cache(c);
    /* shape K: start 32 + K % 16, 4 + 2 * (K / 16) indices, all inside the strip */
    for (uint32_t k = 0; k <= POULSBACK_FLAT_ENTRIES; k++)
        draw(c, MESA_PRIM_QUAD_STRIP, 32u + k % 16u, 4u + 2u * (k / 16u), 0, false, &got);
    CHECK(c->flat && c->flat->count == POULSBACK_FLAT_ENTRIES);
    scans0 = scans;
    draw(c, MESA_PRIM_QUAD_STRIP, 32, 4, 0, false, &got); /* shape 0: the oldest, given up */
    CHECK(scans - scans0 == reads(4, true, false));
    scans0 = scans;
    draw(c, MESA_PRIM_QUAD_STRIP, 32, 12, 0, false, &got); /* the newest is kept */
    CHECK(scans - scans0 == reads(12, true, true));
#endif
    /* the cache holds no reference on the app's buffers (a deleted one's storage goes at once),
     * and its release lets go of every row buffer it made */
    CHECK(vbo->base.reference.count == 1 && ibo->base.reference.count == 1);
    release_cache(c);
    CHECK(live == live0);
    free(c);

    printf("poulsback-flat-cache: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}

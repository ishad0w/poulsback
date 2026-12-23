// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The flat cache (poulsback_flat_cache): a flat draw over buffers that keep their write counts
 * repeats its verdict, canonical list and gathered rows instead of scanning, converting and
 * uploading them every time. Every draw goes through the real poulsback_vertex.c as gpu_draw takes
 * one call (prepare, flat, slice, elements prepare, indices emit, elements emit, release) with fake
 * buffers whose write counts and maps a case sets. The oracle is the draw without the cache: a
 * cached draw's plan and the bytes of its rows equal those of the same draw over the same data
 * with no write count (nothing kept), and the counts show what it did again: the scans of colour
 * rows, the stream uploads and the kept row buffers made. Checked: an indexed gathered draw (lit
 * glxgears' outward quad strip, normals differ within each quad) and an equal one (a face, one
 * normal) drawn four times: scanned once, the gathered rows uploaded once to the stream and then
 * kept in a buffer of their own from the second draw on; a write of the vertex or the index buffer
 * (the entry it makes stale given up), an open map of either and a user vertex pointer; each key
 * field changed alone on a cached shape (start, bias, convention, buffer offset, element layout,
 * restart, colour inputs): computed again; a split plan's partial slices stream their rows; the
 * oldest entry given up at POULSBACK_FLAT_ENTRIES shapes; no reference held on the app's buffers
 * and every row buffer the cache made released.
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
/* the CPU's reads of vertex rows: the flat scan's (elements prepare fetches, it never borrows) */
int poulsback_resource_buffer_fetch_borrow(struct pipe_resource *r, uint64_t first, uint64_t end,
                                           const void **out, size_t *bytes)
{
    (void)first, (void)end;
    scans++;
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
void poulsback_ws_render_sequence(struct poulsback_ws_render *r, uint64_t *address,
                                  uint32_t *handle)
{
    (void)r;
    *address = 0x08000000u;
    *handle = 91;
}

/* ---- the scene: one interleaved VBO (position, normal; stride 24) and a 32-bit index buffer ---- */
#define VERTS 64u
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
        /* vertices 0-31: one normal (a face); 32-63: a new normal every vertex pair */
        v[6 * i + 3] = i < 32 ? 0.0f : (float)(i / 2u);
        v[6 * i + 4] = i < 32 ? 0.0f : 1.0f;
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
    c->base.stream_uploader = (struct u_upload_mgr *)&screen;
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

/* the draws' primitive restart, colour inputs and whether a draw's plan is split (a capacity miss) */
static bool restart, split;
static uint32_t flat_inputs = 2u;

/* One draw of START, COUNT indices (BIAS) of MODE as gpu_draw takes it; ARRAYS draws without
 * indices. */
static void draw(struct poulsback_context *c, enum mesa_prim mode, uint32_t start, uint32_t count,
                 int32_t bias, bool arrays, struct outcome *o)
{
    const struct pipe_draw_info info = {.mode = mode,
                                        .index_size = arrays ? 0 : 4,
                                        .instance_count = 1,
                                        .primitive_restart = restart,
                                        .restart_index = restart ? 0xffffffffu : 0,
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
        result = poulsback_vertex_elements_prepare(c, arrays ? 0 : bias, slice.low, slice.high,
                                                   slice.first_vertex, slice.gather,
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

/* A shape drawn four times: scanned once, its gathered rows streamed once, then kept. */
static void repeated(struct poulsback_context *c, uint32_t start, uint32_t count, bool gathered,
                     bool arrays)
{
    reference(c, MESA_PRIM_QUAD_STRIP, start, count, 0, arrays, &want);
    CHECK(!want.result && (want.provoking != 0) == gathered);
    const unsigned scans0 = scans, uploads0 = uploads, made0 = rows_made;
    for (unsigned k = 0; k < 4; k++) {
        draw(c, MESA_PRIM_QUAD_STRIP, start, count, 0, arrays, &got);
        CHECK(same(&got, &want));
    }
    CHECK(scans - scans0 == 1u);
    CHECK(uploads - uploads0 == (gathered ? 1u : 0u));
    CHECK(rows_made - made0 == (gathered ? 1u : 0u));
}
/* After CHANGE, the shape is computed again from the new bytes: it equals the oracle. */
static void changed(struct poulsback_context *c, uint32_t start, uint32_t count, int32_t bias)
{
    const unsigned scans0 = scans;
    reference(c, MESA_PRIM_QUAD_STRIP, start, count, bias, false, &want);
    draw(c, MESA_PRIM_QUAD_STRIP, start, count, bias, false, &got);
    CHECK(same(&got, &want));
    CHECK(scans - scans0 == 2u); /* the oracle's and the draw's own */
}

/* The same shape again: from the cache, no scan, equal to the oracle drawn last. */
static void hit(struct poulsback_context *c, uint32_t start, uint32_t count, int32_t bias)
{
    const unsigned scans0 = scans;
    draw(c, MESA_PRIM_QUAD_STRIP, start, count, bias, false, &got);
    CHECK(same(&got, &want));
    CHECK(scans == scans0);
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
    /* arrays: the same shapes without indices */
    repeated(c, 32, 32, true, true);
    repeated(c, 0, 32, false, true);

    /* a write of the vertex buffer: new bytes, computed again (now a face: equal) */
    float *v = (float *)vbo->storage.cpu;
    for (uint32_t i = 32; i < VERTS; i++)
        v[6 * i + 3] = 0.0f, v[6 * i + 4] = 0.0f;
    vbo->writes++;
    changed(c, 32, 32, 0);
    CHECK(want.provoking == 0);
    none_stale(c);
    for (uint32_t i = 32; i < VERTS; i++)
        v[6 * i + 3] = (float)(i / 2u), v[6 * i + 4] = 1.0f;
    vbo->writes++;
    changed(c, 32, 32, 0);
    CHECK(want.provoking != 0);
    /* a write of the index buffer: the strip runs backwards */
    uint32_t *ix = (uint32_t *)ibo->storage.cpu;
    for (uint32_t i = 32; i < VERTS; i++)
        ix[i] = 32u + (VERTS - 1u - i);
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
    restart = true; /* primitive restart (no index is the restart index) */
    changed(c, 32, 28, 0);
    restart = false;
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
    CHECK(scans - scans0 == 3u && uploads - uploads0 == 3u);
    vbo->mapped = false;
    ibo->mapped = true;
    scans0 = scans;
    for (unsigned k = 0; k < 3; k++)
        draw(c, MESA_PRIM_QUAD_STRIP, 32, 32, 0, false, &got);
    CHECK(scans - scans0 == 3u);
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

#ifdef POULSBACK_FLAT_ENTRIES
    /* the oldest shape goes when a new one finds the cache full */
    release_cache(c);
    /* shape K: start K % 32, 4 + 2 * (K / 32) indices, all inside the buffers */
    for (uint32_t k = 0; k <= POULSBACK_FLAT_ENTRIES; k++)
        draw(c, MESA_PRIM_QUAD_STRIP, k % 32u, 4u + 2u * (k / 32u), 0, false, &got);
    CHECK(c->flat && c->flat->count == POULSBACK_FLAT_ENTRIES);
    scans0 = scans;
    draw(c, MESA_PRIM_QUAD_STRIP, 0, 4, 0, false, &got); /* shape 0: the oldest, given up */
    CHECK(scans - scans0 == 1u);
    scans0 = scans;
    draw(c, MESA_PRIM_QUAD_STRIP, 0, 8, 0, false, &got); /* the newest is kept */
    CHECK(scans == scans0);
#endif
    /* the cache holds no reference on the app's buffers (a deleted one's storage goes at once),
     * and its release lets go of every row buffer it made */
    CHECK(vbo->base.reference.count == 1 && ibo->base.reference.count == 1);
    release_cache(c);
    CHECK(live == live0);

    printf("poulsback-flat-cache: %u checks, %u failures\n", checks, failures);
    return failures ? 1 : 0;
}

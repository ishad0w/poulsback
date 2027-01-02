// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The primitives a draw's index plan emits. Every draw goes through the real
 * poulsback_vertex.c as gpu_draw calls it (prepare, capacity split, slice,
 * elements prepare, indices emit, elements emit) with fake BOs, a fake frame
 * stream and Mesa's own index generators and translators. Each emitted
 * primitive is read back the way the GPU fetches it (index, then element
 * address + index * stride), decoded to the source vertex it stores and compared
 * in order with the GL reference: the vertices, their winding, the provoking
 * vertex (the last one of the primitive) and, for quads, their diagonal.
 * Incomplete counts, counts below one primitive and every start are drawn.
 * Index sources end on a protected page and every stream reservation has a
 * guard: a read past the source or a write past the reservation fails the case
 * without a sanitizer. A sanitizer build also instruments what the plan
 * malloc()s. */
#include "poulsback_vertex.c"
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

static unsigned checks;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            abort();                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)

struct u_upload_mgr {
    unsigned unused;
};
struct buffer {
    struct pipe_resource base;
    struct poulsback_resource_gpu storage;
};
/* every GPU-visible allocation: BOs, the sequence, stream blocks, uploads */
#define MAX_ALLOC 64
static struct {
    uint32_t handle;
    uint64_t va;
    size_t bytes;
    uint8_t *cpu;
    bool stream;
} alloc[MAX_ALLOC];
static unsigned allocs;
static uint32_t next_handle = 300;
static uint64_t next_va = 0x10000000u;
static struct pipe_screen screen;
static char case_text[192];
#define GUARD 64u

/* Memory that ends on a protected page. */
static void *guarded(size_t bytes, size_t *length)
{
    const size_t page = 4096, body = (bytes + page - 1) & ~(page - 1);
    uint8_t *map =
        mmap(NULL, body + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(map != MAP_FAILED);
    CHECK(!mprotect(map + body, page, PROT_NONE));
    *length = body + page;
    return map + body - bytes;
}
static void release_guarded(void *memory, size_t bytes, size_t length)
{
    const size_t page = 4096, body = (bytes + page - 1) & ~(page - 1);
    CHECK(!munmap((uint8_t *)memory + bytes - body, length));
}
static void protected_page(int sig)
{
    static const char text[] = "\nFATAL: a fault (a read past an index source): ";
    (void)sig;
    if (write(2, text, sizeof(text) - 1) < 0 || write(2, case_text, strlen(case_text)) < 0 ||
        write(2, "\n", 1) < 0)
        _exit(2);
    _exit(2);
}

static void add_alloc(uint32_t handle, uint64_t va, size_t bytes, void *cpu, bool stream)
{
    CHECK(allocs < MAX_ALLOC);
    alloc[allocs++] = (__typeof__(alloc[0])){handle, va, bytes, cpu, stream};
}
static void remove_alloc(uint32_t handle)
{
    for (unsigned i = 0; i < allocs; i++)
        if (alloc[i].handle == handle) {
            alloc[i] = alloc[--allocs];
            return;
        }
    CHECK(0);
}
static unsigned stream_overruns;
static void free_streams(void)
{
    unsigned k = 0;
    for (unsigned i = 0; i < allocs; i++) {
        if (alloc[i].stream) {
            for (unsigned b = 0; b < GUARD; b++)
                if (alloc[i].cpu[alloc[i].bytes + b] != 0xee) {
                    stream_overruns++;
                    break;
                }
            free(alloc[i].cpu);
        } else
            alloc[k++] = alloc[i];
    }
    allocs = k;
}
static uint8_t *gpu_read(uint32_t handle, uint64_t address, size_t bytes, const char *what)
{
    for (unsigned i = 0; i < allocs; i++)
        if (alloc[i].handle == handle) {
            if (address < alloc[i].va || address + bytes > alloc[i].va + alloc[i].bytes) {
                fprintf(stderr,
                        "  GPU read of %s beyond its BO: handle %u va 0x%llx+%zu, BO 0x%llx+%zu\n",
                        what, handle, (unsigned long long)address, bytes,
                        (unsigned long long)alloc[i].va, alloc[i].bytes);
                return NULL;
            }
            return alloc[i].cpu + (address - alloc[i].va);
        }
    fprintf(stderr, "  GPU read of %s from unknown handle %u\n", what, handle);
    return NULL;
}

static unsigned upload_live;
void u_upload_alloc_ref(struct u_upload_mgr *upload, unsigned minimum, unsigned size,
                        unsigned alignment, unsigned *offset, struct pipe_resource **r, void **ptr)
{
    (void)upload, (void)minimum, (void)alignment;
    struct buffer *b = calloc(1, sizeof(*b));
    uint8_t *cpu = malloc(size + 16u);
    CHECK(b && cpu);
    memset(cpu, 0xcd, size + 16u);
    b->storage = (struct poulsback_resource_gpu){next_handle++, next_va, size + 16u, cpu};
    next_va += ((uint64_t)size + 16u + 0xfffu) & ~UINT64_C(0xfff);
    add_alloc(b->storage.handle, b->storage.gpu_va, b->storage.bytes, cpu, false);
    b->base.screen = &screen;
    pipe_reference_init(&b->base.reference, 1);
    upload_live++;
    *offset = 16u;
    *r = &b->base;
    *ptr = cpu + 16u;
}
void u_upload_unmap(struct u_upload_mgr *upload)
{
    (void)upload;
}
static void screen_destroy(struct pipe_screen *s, struct pipe_resource *r)
{
    (void)s;
    struct buffer *b = (struct buffer *)r;
    remove_alloc(b->storage.handle);
    free((void *)b->storage.cpu);
    free(b);
    upload_live--;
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
/* the vertex fetch's readers: the plain ones, beside no transfer */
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
int poulsback_resource_buffer_fetch_borrow(struct pipe_resource *r, uint64_t first, uint64_t end,
                                           const void **out, size_t *bytes)
{
    (void)first, (void)end;
    return poulsback_resource_buffer_borrow(r, out, bytes);
}
/* the bytes the last direct index list marked as read */
static size_t read_offset, read_bytes;
int poulsback_resource_buffer_read(struct pipe_resource *r, uint64_t seq, size_t offset,
                                   size_t bytes, struct poulsback_resource_gpu *out)
{
    read_offset = offset, read_bytes = bytes;
    return poulsback_resource_buffer_get(r, seq, out);
}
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
    (void)r, (void)range;
    *writes = 0;
    return false;
}
void poulsback_resource_index_range_keep(struct pipe_resource *r,
                                         const struct poulsback_index_range *range, uint32_t writes)
{
    (void)r, (void)range, (void)writes;
}
static uint64_t stream_left;
int poulsback_ws_render_stream(struct poulsback_ws_render *render, uint32_t bytes,
                               uint32_t alignment, void **cpu, uint64_t *address, uint32_t *handle)
{
    (void)render;
    CHECK(alignment == 4u || alignment == 16u);
    if (bytes > stream_left)
        return -E2BIG;
    stream_left -= bytes;
    uint8_t *p = malloc((size_t)bytes + GUARD);
    CHECK(p);
    memset(p, 0xcd, bytes); /* a byte nothing wrote reads back as 0xcd */
    memset(p + bytes, 0xee, GUARD);
    *cpu = p;
    *handle = next_handle++;
    *address = next_va;
    CHECK(!(next_va % alignment));
    next_va += ((uint64_t)bytes + 0xfffu) & ~UINT64_C(0xfff);
    add_alloc(*handle, *address, bytes, p, true);
    return 0;
}
/* Primitive/index preparation never requests shader-local scratch. */
int poulsback_ws_render_witness(struct poulsback_ws_render *render, const char *name,
                                uint32_t *address)
{
    (void)render, (void)name, (void)address;
    CHECK(!"primitive preparation must not take a truncation witness");
    return -ENODEV;
}
int poulsback_ws_render_local(struct poulsback_ws_render *render, enum poulsback_local_stage stage,
                              uint32_t stride, uint32_t bytes, uint64_t *address)
{
    (void)render, (void)stage, (void)stride, (void)bytes, (void)address;
    CHECK(!"primitive preparation must not take shader scratch");
    return -ENODEV;
}
/* The vertex module counts its links (poulsback_metrics.h); the counters' own file, with the
 * resource layer it reports, stays out of this link. No case here links a layout, so the model
 * counts none (poulsback-blitter-shaders asserts the counts of real links). */
static unsigned compiled;
/* The fragment layer's count of bodies without a truncation witness; none is compiled here. */
void poulsback_metrics_loop_unwitnessed(void)
{
}
void poulsback_metrics_work_given_up(void)
{
}
void poulsback_metrics_compiled(enum poulsback_metrics_compile what)
{
    (void)what;
    compiled++;
}
static uint16_t sequence_words[POULSBACK_FRAME_SEQUENCE];
void poulsback_ws_render_sequence(struct poulsback_ws_render *r, uint64_t *address,
                                  uint32_t *handle)
{
    (void)r;
    *address = 0x08000000u;
    *handle = 91;
}

/* ---- the source vertices: element 0 is the id as a float, element 1 a
 * checksum of it ---- */
enum vlayout { BO_FLOAT2, BO_FLOAT4_COLOR, USER_FLOAT3, BO_UNALIGNED6, USER_TWO_BUFFERS, LAYOUTS };
static const char *const layout_name[] = {"bo-f2", "bo-f4+ub4", "user-f3", "bo-unaligned",
                                          "user-2buf"};

struct draw_case {
    enum mesa_prim mode;
    unsigned start, count;
    unsigned index_size; /* 0: arrays */
    bool user_indices;
    bool misaligned; /* user indices one byte off their natural alignment */
    bool wide;       /* 32-bit indices spanning more than 16 bits */
    int32_t bias;
    unsigned splits; /* forced capacity splits before slicing */
    bool flatshade_first;
    enum vlayout layout;
    uint64_t stream_cap;
    bool edges; /* polygon mode LINE: an EDGETRIS list, [i0 i1 i2 0x0700] per triangle */
    bool drawn; /* every primitive is drawn: a capacity miss fails the case */
    /* a flat draw whose colours read element 1 (USER_TWO_BUFFERS: a value of its own per vertex)
     * alone: every corner fetches element 1 of its primitive's provoking vertex */
    bool flat;
};

/* A primitive: its vertex ids, the one it provokes and, for a quad, its four
 * corners in order. */
struct prim {
    uint32_t v[3], pv, quad[4];
};

static float id_of(const uint8_t *p)
{
    float f;
    memcpy(&f, p, 4);
    return f;
}

/* The GL primitives of COUNT vertices whose ids are IDS, in order: the
 * incomplete tail is not drawn. A quad is its two triangles. */
static unsigned reference(const struct draw_case *d, const uint32_t *ids, struct prim *ref)
{
    const unsigned n = d->count;
    const bool first = d->flatshade_first;
    unsigned t = 0;
    switch (d->mode) {
    case MESA_PRIM_POINTS:
        for (unsigned i = 0; i < n; i++, t++)
            ref[t] = (struct prim){{ids[i]}, ids[i]};
        break;
    case MESA_PRIM_LINES:
    case MESA_PRIM_LINE_STRIP:
    case MESA_PRIM_LINE_LOOP: {
        const unsigned step = d->mode == MESA_PRIM_LINES ? 2 : 1;
        for (unsigned i = 0; i + 1 < n; i += step, t++)
            ref[t] = (struct prim){{ids[i], ids[i + 1]}, first ? ids[i] : ids[i + 1]};
        if (d->mode == MESA_PRIM_LINE_LOOP && n >= 2)
            ref[t++] = (struct prim){{ids[n - 1], ids[0]}, first ? ids[n - 1] : ids[0]};
        break;
    }
    case MESA_PRIM_TRIANGLES:
        for (unsigned i = 0; i + 2 < n; i += 3, t++)
            ref[t] = (struct prim){{ids[i], ids[i + 1], ids[i + 2]}, first ? ids[i] : ids[i + 2]};
        break;
    case MESA_PRIM_TRIANGLE_FAN:
        for (unsigned i = 0; i + 2 < n; i++, t++)
            ref[t] =
                (struct prim){{ids[0], ids[i + 1], ids[i + 2]}, first ? ids[i + 1] : ids[i + 2]};
        break;
    case MESA_PRIM_POLYGON: /* the first vertex provokes, whichever convention */
        for (unsigned i = 0; i + 2 < n; i++, t++)
            ref[t] = (struct prim){{ids[0], ids[i + 1], ids[i + 2]}, ids[0]};
        break;
    case MESA_PRIM_TRIANGLE_STRIP:
        for (unsigned i = 0; i + 2 < n; i++, t++) {
            ref[t] = (struct prim){{ids[i], ids[i + 1], ids[i + 2]}, first ? ids[i] : ids[i + 2]};
            if (i & 1)
                ref[t].v[0] = ids[i + 1], ref[t].v[1] = ids[i];
        }
        break;
    case MESA_PRIM_QUADS:
    case MESA_PRIM_QUAD_STRIP: {
        const bool strip = d->mode == MESA_PRIM_QUAD_STRIP;
        for (unsigned i = 0; i + 3 < n; i += strip ? 2 : 4) {
            struct prim q = {{0}};
            /* a quad strip's pairs run along its sides */
            const unsigned corner[4] = {0, 1, strip ? 3 : 2, strip ? 2 : 3};
            for (unsigned k = 0; k < 4; k++)
                q.quad[k] = ids[i + corner[k]];
            ref[t++] = q;
            ref[t++] = q;
        }
        break;
    }
    default:
        CHECK(0);
    }
    return t;
}
static bool same_triangle(const uint32_t a[3], const uint32_t b[3])
{
    for (unsigned r = 0; r < 3; r++)
        if (a[0] == b[r] && a[1] == b[(r + 1) % 3] && a[2] == b[(r + 2) % 3])
            return true;
    return false;
}
/* The corners of QUAD that the triangle TRI takes, as a bit mask, or 0 when it
 * takes another vertex or runs the quad against its order. */
static unsigned quad_corners(const uint32_t quad[4], const uint32_t tri[3])
{
    unsigned at[3], mask = 0, lap = 0;
    for (unsigned i = 0; i < 3; i++) {
        for (at[i] = 0; at[i] < 4 && quad[at[i]] != tri[i]; at[i]++) {
        }
        if (at[i] == 4)
            return 0;
        mask |= 1u << at[i];
    }
    for (unsigned i = 0; i < 3; i++)
        lap += (at[(i + 1) % 3] + 4u - at[i]) % 4u;
    return lap == 4 && __builtin_popcount(mask) == 3 ? mask : 0;
}

static unsigned vertices_per_prim(enum mesa_prim mode)
{
    return mesa_vertices_per_prim(u_reduced_prim(mode));
}

static unsigned cases, case_failures, capacity_misses, failures_shown;
static const unsigned failures_listed = 12;
static void case_fail(const char *what)
{
    case_failures++;
    if (failures_shown < failures_listed) {
        failures_shown++;
        fprintf(stderr, "CASE FAIL %s: %s\n", case_text, what);
    }
}

static void run(struct draw_case *d)
{
    struct poulsback_context *c = calloc(1, sizeof(*c));
    struct state raster = {.kind = RASTER}, ve = {.kind = ELEMENTS};
    CHECK(c);
    raster.u.raster.flatshade_first = d->flatshade_first;
    raster.u.raster.fill_front = raster.u.raster.fill_back =
        d->edges ? PIPE_POLYGON_MODE_LINE : PIPE_POLYGON_MODE_FILL;
    c->bound[RASTER] = &raster;
    c->bound[ELEMENTS] = &ve;
    c->row_uploader = (struct u_upload_mgr *)&screen; /* any non-NULL */
    stream_left = d->stream_cap ? d->stream_cap : POULSBACK_FRAME_VERTEX_BYTES;
    cases++;
    next_va = 0x10000000u;
    snprintf(case_text, sizeof(case_text),
             "mode %u%s start %u count %u isz %u%s%s%s bias %d splits %u pv%s%s %s cap %llu",
             d->mode, d->edges ? " edges" : "", d->start, d->count, d->index_size,
             d->index_size && d->user_indices ? " user" : "", d->misaligned ? " misaligned" : "",
             d->wide ? " wide" : "", d->bias, d->splits, d->flatshade_first ? "first" : "last",
             d->flat ? " flat" : "", layout_name[d->layout], (unsigned long long)d->stream_cap);
    /* index data: a deterministic map from element j to vertex id */
    uint32_t *ids = malloc(sizeof(uint32_t) * (d->count + 1u));
    uint8_t *index_data = NULL, *index_base = NULL;
    size_t index_length = 0, index_bytes = 0;
    struct buffer *ib = NULL;
    CHECK(ids);
    unsigned max_vertex = 0;
    if (d->index_size) {
        const unsigned range = d->index_size == 1 ? 256u
                               : d->wide          ? 69000u
                               : d->count > 1000  ? 60000u
                                                  : 5000u;
        index_bytes = ((size_t)d->start + d->count) * d->index_size;
        /* the data ends on the protected page, or one byte before it when
         * the pointer must be odd */
        index_data = index_base = guarded(index_bytes + d->misaligned, &index_length);
        memset(index_data, 0x5a, index_bytes);
        for (unsigned j = 0; j < d->count; j++) {
            uint32_t v = (uint32_t)((j * 2654435761u) % range);
            if (d->wide && j < 4)
                v = j ? 68000u + j : 3u; /* a range over 16 bits */
            ids[j] = v + d->bias;
            if (ids[j] > max_vertex)
                max_vertex = ids[j];
            uint8_t *dst = index_data + ((size_t)d->start + j) * d->index_size;
            if (d->index_size == 1)
                *dst = (uint8_t)v;
            else if (d->index_size == 2) {
                uint16_t w = (uint16_t)v;
                memcpy(dst, &w, 2);
            } else
                memcpy(dst, &v, 4);
        }
        if (!d->user_indices) {
            ib = calloc(1, sizeof(*ib));
            CHECK(ib);
            ib->storage =
                (struct poulsback_resource_gpu){next_handle++, next_va, index_bytes, index_data};
            next_va += (index_bytes + 0xfffu) & ~(size_t)0xfff;
            add_alloc(ib->storage.handle, ib->storage.gpu_va, index_bytes, index_data, false);
        }
    } else
        for (unsigned j = 0; j < d->count; j++)
            ids[j] = d->start + j, max_vertex = d->start + j;
    const unsigned nv = max_vertex + 1u;
    /* vertex data */
    unsigned stride, buffers = 1;
    ve.u.ve.count = 1;
    ve.u.ve.element[0] = (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32_FLOAT};
    switch (d->layout) {
    case BO_FLOAT2:
        stride = 8;
        break;
    case BO_FLOAT4_COLOR:
        stride = 20;
        ve.u.ve.count = 2;
        ve.u.ve.element[0].src_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
        ve.u.ve.element[1] = (struct pipe_vertex_element){.src_offset = 16,
                                                          .src_format = PIPE_FORMAT_R8G8B8A8_UNORM};
        break;
    case USER_FLOAT3:
        stride = 12;
        ve.u.ve.element[0].src_format = PIPE_FORMAT_R32G32B32_FLOAT;
        break;
    case BO_UNALIGNED6:
        stride = 14; /* not a multiple of 4: staged */
        ve.u.ve.element[0].src_format = PIPE_FORMAT_R32G32B32_FLOAT;
        break;
    case USER_TWO_BUFFERS:
    default:
        stride = 16;
        buffers = 2;
        ve.u.ve.count = 2;
        ve.u.ve.element[0].src_format = PIPE_FORMAT_R32G32B32A32_FLOAT;
        ve.u.ve.element[1] = (struct pipe_vertex_element){.vertex_buffer_index = 1,
                                                          .src_format = PIPE_FORMAT_R32_FLOAT};
        break;
    }
    for (unsigned i = 0; i < ve.u.ve.count; i++) {
        unsigned b = ve.u.ve.element[i].vertex_buffer_index;
        ve.u.ve.element[i].src_stride = b ? 4 : stride;
        ve.u.ve.components[i] = 4;
        /* the byte size the element state's create hook derives */
        ve.u.ve.bytes[i] = (uint8_t)util_format_get_blocksize(ve.u.ve.element[i].src_format);
    }
    const bool user = d->layout == USER_FLOAT3 || d->layout == USER_TWO_BUFFERS;
    uint8_t *vdata[2] = {0};
    struct buffer *vb[2] = {0};
    const unsigned offset = 32; /* buffer_offset */
    for (unsigned b = 0; b < buffers; b++) {
        unsigned s = b ? 4 : stride;
        size_t bytes = offset + (size_t)nv * s;
        vdata[b] = malloc(bytes);
        CHECK(vdata[b]);
        memset(vdata[b], 0x77, bytes);
        for (unsigned v = 0; v < nv; v++) {
            float id = (float)v, check = (float)(v * 3u + 1u);
            memcpy(vdata[b] + offset + (size_t)v * s, b ? &check : &id, 4);
            if (!b && s >= 8)
                memcpy(vdata[b] + offset + (size_t)v * s + 4, &check, 4);
        }
        c->vb[b] = (struct pipe_vertex_buffer){.is_user_buffer = user, .buffer_offset = offset};
        if (user)
            c->vb[b].buffer.user = vdata[b];
        else {
            vb[b] = calloc(1, sizeof(*vb[b]));
            CHECK(vb[b]);
            vb[b]->storage =
                (struct poulsback_resource_gpu){next_handle++, next_va, bytes, vdata[b]};
            next_va += (bytes + 0xfffu) & ~(size_t)0xfff;
            add_alloc(vb[b]->storage.handle, vb[b]->storage.gpu_va, bytes, vdata[b], false);
            c->vb[b].buffer.resource = &vb[b]->base;
        }
    }
    c->vb_count = buffers;

    struct pipe_draw_info info = {.mode = d->mode,
                                  .index_size = d->index_size,
                                  .has_user_indices = d->index_size && d->user_indices,
                                  .instance_count = 1};
    if (d->index_size)
        info.index.user = d->user_indices ? index_data : NULL;
    if (ib)
        info.index.resource = &ib->base;
    const struct pipe_draw_start_count_bias draw = {d->start, d->count, d->bias};
    const unsigned per = vertices_per_prim(d->mode);
    struct prim *ref = calloc(d->count + 2u, sizeof(*ref)),
                *got = calloc(d->count + 2u, sizeof(*got));
    CHECK(ref && got);
    const unsigned ref_count = reference(d, ids, ref);
    unsigned drawn = 0;
    bool bad = false, reported = false;

    /* gpu_draw's loop for one draw */
    struct poulsback_index_plan indices;
    memset(&indices, 0xa5, sizeof(indices)); /* gpu_draw zero-inits; prepare must set all */
    int result = poulsback_vertex_indices_prepare(c, &info, &draw, &indices);
    if (d->flat && (!result || result == -E2BIG)) {
        const int flat = poulsback_vertex_indices_flat(c, &info, &draw, &indices, 2u);
        result = flat ? flat : result;
        if (!result && indices.provoking != (per == 1 ? 0u : 2u)) {
            case_fail("a flat draw's colour element is not taken from the provoking vertex");
            bad = reported = true;
        }
    }
    if (!result && (indices.count % per || indices.output_count % per)) {
        /* Mesa's converters step by whole primitives and do not trim: given a
         * partial one they read and write past the ends of their buffers */
        case_fail("the plan converts an incomplete primitive");
        bad = reported = true;
    }
    if (result == -E2BIG && !poulsback_vertex_indices_split(&indices, &info))
        result = 0;
    for (unsigned s = 0; !result && !bad && s < d->splits; s++)
        if (poulsback_vertex_indices_split(&indices, &info))
            break;
    c->buffers_in_parts = &in_parts;
    uint32_t offset_i = 0;
    unsigned slices = 0;
    while (!result && !bad) {
        struct poulsback_index_plan slice;
        memset(&slice, 0xa5, sizeof(slice));
        result = poulsback_vertex_indices_slice(&indices, offset_i, &slice);
        if (result)
            break;
        slices++;
        if (!d->stream_cap)
            stream_left = POULSBACK_FRAME_VERTEX_BYTES;
        struct poulsback_vertex_plan inputs;
        struct poulsback_frame_gpu_draw g;
        memset(&inputs, 0xa5, sizeof(inputs));
        memset(&g, 0xa5, sizeof(g));
        /* gpu_operation: a slice beyond sixteen bits is a capacity miss; single_draw gathers a
         * canonical slice whose rows' copy no frame holds once */
        for (bool gathered = false;; gathered = true) {
            result = slice.high > 0xffffu
                         ? -E2BIG
                         : poulsback_vertex_elements_prepare(
                               c, info.index_size ? draw.index_bias : 0, slice.low, slice.high,
                               slice.first_vertex, slice.gather, slice.span, slice.provoking, per,
                               slice.flat, &inputs);
            if (gathered || result != -E2BIG || !indices.canonical || slice.gather)
                break;
            poulsback_vertex_indices_gather(&slice);
        }
        if (result)
            inputs.upload = NULL;
        else {
            poulsback_vertex_indices_list(&slice, &g);
            g.element_count = inputs.element_count;
            memcpy(g.element, inputs.element, g.element_count * sizeof(*g.element));
            if (slice.direct) {
                struct poulsback_resource_gpu buffer;
                CHECK(!poulsback_resource_buffer_peek(slice.resource, &buffer));
                g.index_handle = buffer.handle;
                g.index_address = buffer.gpu_va + (uint64_t)slice.start * slice.size;
            }
            result = poulsback_vertex_indices_emit(c, &slice, 1, &g);
            if (!result)
                result = poulsback_vertex_elements_emit(c, &inputs, 1, &g);
            if (result)
                poulsback_vertex_elements_release(&inputs);
        }
        if (result) {
            /* gpu_draw halves the slices of a capacity miss and tries again */
            if (poulsback_context_capacity(result) &&
                !poulsback_vertex_indices_split(&indices, &info)) {
                result = 0;
                continue;
            }
            break;
        }
        /* decode as the GPU fetches: an EDGETRIS list has four 16-bit shorts per triangle, the
         * flags last; every other list is whole primitives of vertex indices */
        const unsigned step = g.edges ? 4u : per;
        if (g.count % step || g.edges != (d->edges && per == 3) || (g.edges && g.index32) ||
            g.points + g.lines + g.edges > 1) {
            case_fail("an emitted list is not whole primitives of its type");
            bad = reported = true;
        }
        const unsigned isz = g.index32 ? 4u : 2u;
        const uint8_t *ix =
            bad ? NULL
                : gpu_read(g.index_handle, g.index_address, (size_t)g.count * isz, "indices");
        if (!ix)
            bad = true;
        for (unsigned t = 0; ix && t < g.count / step && !bad; t++) {
            struct prim p = {0};
            if (g.edges) {
                uint16_t flags;
                memcpy(&flags, ix + ((size_t)step * t + 3u) * 2u, 2);
                /* a quad's pair hides its diagonal 1-3 (EMGD: 0500 then 0300); a slice
                 * starts at a pair. The oracle uses the absolute primitive number so an
                 * incorrectly split pair cannot restart the expected flags. */
                const bool quad = d->mode == MESA_PRIM_QUADS || d->mode == MESA_PRIM_QUAD_STRIP;
                const uint16_t want = !quad ? 0x0700u : drawn & 1u ? 0x0300u : 0x0500u;
                if (flags != want) {
                    fprintf(stderr, "  triangle %u flags %04x\n", t, flags);
                    bad = true;
                    break;
                }
            }
            float colour[3] = {0};
            for (unsigned k = 0; k < per; k++) {
                uint32_t v;
                if (isz == 2) {
                    uint16_t w;
                    memcpy(&w, ix + (size_t)(step * t + k) * 2u, 2);
                    v = w;
                } else
                    memcpy(&v, ix + (size_t)(step * t + k) * 4u, 4);
                const struct poulsback_frame_gpu_element *e = &g.element[0];
                const uint8_t *q = gpu_read(e->handle, e->address + (uint64_t)v * e->stride,
                                            e->dwords * 4u, "vertex");
                if (!q) {
                    fprintf(stderr, "  slice %u primitive %u index %u\n", slices, t, v);
                    bad = true;
                    break;
                }
                float f = id_of(q);
                p.v[k] = f >= 0 && f < 16777216.0f && (float)(uint32_t)f == f ? (uint32_t)f
                                                                              : 0xffffffffu;
                /* the other element of the same vertex agrees */
                if (g.element_count > 1 && p.v[k] != 0xffffffffu) {
                    const struct poulsback_frame_gpu_element *e1 = &g.element[1];
                    const uint8_t *r = gpu_read(e1->handle, e1->address + (uint64_t)v * e1->stride,
                                                e1->dwords * 4u, "vertex[1]");
                    if (!r)
                        bad = true;
                    else
                        colour[k] = id_of(r);
                } else if (e->dwords >= 8u) /* coalesced rows: input 1 in the second vec4 */
                    colour[k] = id_of(q + 16);
                if (stride >= 8 && d->layout != BO_UNALIGNED6 && p.v[k] != 0xffffffffu &&
                    id_of(q + 4) != (float)(p.v[k] * 3u + 1u)) {
                    fprintf(stderr, "  vertex %u second dword %g\n", p.v[k], id_of(q + 4));
                    bad = true;
                }
            }
            /* element 1 is the vertex's own, or the provoking one's in a flat draw */
            for (unsigned k = 0; !bad && d->layout == USER_TWO_BUFFERS && k < per; k++) {
                const uint32_t own = d->flat ? p.v[per - 1u] : p.v[k];
                if (p.v[k] != 0xffffffffu && colour[k] != (float)(own * 3u + 1u)) {
                    fprintf(stderr, "  element 1 of vertex %u: %g\n", p.v[k], colour[k]);
                    bad = true;
                }
            }
            if (bad)
                break;
            p.pv = p.v[per - 1u]; /* the hardware provokes the last index */
            if (drawn >= ref_count) {
                fprintf(stderr, "  extra primitive %u (%u %u %u)\n", drawn, p.v[0], p.v[1], p.v[2]);
                bad = true;
                break;
            }
            got[drawn++] = p;
        }
        poulsback_vertex_elements_release(&inputs);
        if (bad)
            break;
        offset_i += slice.count;
    }
    poulsback_vertex_indices_release(&indices);
    if (result == 1)
        result = 0;
    if (!bad && !result && drawn != ref_count) {
        fprintf(stderr, "  drew %u of %u primitives\n", drawn, ref_count);
        bad = true;
    }
    for (unsigned t = 0; !bad && !result && t < drawn; t++) {
        const struct prim *w = &ref[t], *p = &got[t];
        bool ok;
        if (d->edges && (d->mode == MESA_PRIM_QUADS || d->mode == MESA_PRIM_QUAD_STRIP)) {
            /* EDGETRIS flags belong to the exact ordered split: 0500 hides 1-3
             * in (v0 v1 v3), 0300 hides 3-1 in (v1 v2 v3). Both provoke v3, the
             * strip's last vertex: its quad starts one corner earlier. */
            const unsigned first = d->mode == MESA_PRIM_QUAD_STRIP ? 3u : 0;
            const unsigned corner = first + (t & 1u);
            const uint32_t last = w->quad[(first + 3u) % 4u];
            const uint32_t want[3] = {w->quad[corner % 4u], w->quad[(corner + 1u) % 4u], last};
            ok = !memcmp(p->v, want, sizeof(want)) && p->pv == last;
        } else if (d->mode == MESA_PRIM_QUADS || d->mode == MESA_PRIM_QUAD_STRIP) {
            /* the quad's two triangles: its corners in order, split along
             * one diagonal, and one provoking vertex */
            const unsigned a = quad_corners(w->quad, p->v);
            ok = a && p->pv == p[(t & 1u) ? -1 : 1].pv;
            if (ok && !(t & 1u)) {
                const unsigned b = quad_corners(w->quad, p[1].v);
                ok = b && ((a & b) == 5u || (a & b) == 10u);
            }
        } else if (per == 3)
            ok = same_triangle(p->v, w->v) && p->pv == w->pv;
        else if (per == 2)
            ok = p->pv == w->pv && ((p->v[0] == w->v[0] && p->v[1] == w->v[1]) ||
                                    (p->v[0] == w->v[1] && p->v[1] == w->v[0]));
        else
            ok = p->v[0] == w->v[0];
        if (!ok) {
            fprintf(stderr, "  primitive %u: got (%u %u %u) want (%u %u %u) provoking %u\n", t,
                    p->v[0], p->v[1], p->v[2], w->v[0], w->v[1], w->v[2], w->pv);
            bad = true;
        }
    }
    const bool capacity = result == -E2BIG || result == -ENOSPC;
    free_streams();
    if (stream_overruns) {
        stream_overruns = 0;
        case_fail("a write past a stream reservation");
    } else if (capacity && !bad && !d->drawn)
        capacity_misses++;
    else if ((bad || result) && !reported) {
        char what[96];
        snprintf(what, sizeof(what), "result %d, drawn %u/%u, slices %u", result, drawn, ref_count,
                 slices);
        case_fail(what);
    }
    for (unsigned b = 0; b < buffers; b++) {
        if (vb[b]) {
            remove_alloc(vb[b]->storage.handle);
            free(vb[b]);
        }
        free(vdata[b]);
    }
    if (ib) {
        remove_alloc(ib->storage.handle);
        free(ib);
    }
    if (index_base)
        release_guarded(index_base, index_bytes + d->misaligned, index_length);
    free(ids);
    free(ref);
    free(got);
    free(c->index_scratch);
    free(c);
    CHECK(!upload_live);
}

/* one index source: ARRAYS, or a size, an owner, its range and its alignment */
struct source {
    unsigned size;
    bool user, wide, misaligned;
};
static const struct source sources[] = {
    {0},
    {1, true},
    {1, false},
    {2, true},
    {2, false},
    {2, true, false, true},
    {4, true},
    {4, false},
    {4, true, true},
    {4, false, true},
    {4, true, false, true},
    {4, true, true, true},
};

/* HW-RASTER-005's measured map: the flag bit that draws edge k (i_k to the next index) under a
 * top-down viewport (the window, whole or a part) and a bottom-up one (Sy > 0, an FBO's). */
static const uint16_t edge_bit[2][3] = {{0x100, 0x200, 0x400}, {0x200, 0x400, 0x100}};

/* P's list on an SGX535 under BOTTOM_UP. */
static void edges_listed(const struct poulsback_index_plan *p, bool bottom_up, void *out)
{
    static struct poulsback_context c = {.core = SGX_USE_SGX535};
    c.viewport.scale[1] = bottom_up ? 1.0f : -1.0f;
    edge_list(&c, p, out);
}

/* The flag short that draws the edges k set in EDGES (bit k) under BOTTOM_UP. */
static uint16_t edge_word(unsigned edges, bool bottom_up)
{
    uint16_t word = 0;
    for (unsigned k = 0; k < 3; ++k)
        if (edges >> k & 1u)
            word |= edge_bit[bottom_up][k];
    return word;
}

/* Direct edge sources retain original vertices across index rebases. */
static void test_edge_sources(void)
{
    struct poulsback_context c = {0};
    struct state states[2] = {0};
    struct poulsback_vertex_shader vs = {0};
    uint8_t bytes[32] = {0};
    struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .index_size = 2};
    struct pipe_draw_start_count_bias draw = {.index_bias = -2};
    struct poulsback_index_plan p = {.edges = true, .low = 5, .high = 7};
    c.bound[VS] = &states[0];
    c.bound[ELEMENTS] = &states[1];
    states[0].u.vs.gpu = &vs;
    vs.edge_flags = true;
    vs.ir.output_count = 1;
    vs.ir.output[0].location = VARYING_SLOT_EDGE;
    vs.ir.output[0].written = 1;
    vs.ir.output[0].source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 0};
    states[1].u.ve.count = 1;
    states[1].u.ve.element[0] = (struct pipe_vertex_element){
        .src_format = PIPE_FORMAT_R8_USCALED, .src_stride = 2, .src_offset = 1};
    c.vb_count = 1;
    c.vb[0].is_user_buffer = true;
    c.vb[0].buffer.user = bytes;
    bytes[7] = 1;
    bytes[9] = 0;
    bytes[11] = 9;
    CHECK(poulsback_vertex_shader_edge_input(&vs) == 0);
    CHECK(!edge_source(&c, &info, &draw, &p));
    p.first_vertex = 5;
    p.size = 2;
    p.output_count = 3;
    uint16_t tuple[4] = {0, 1, 2, 0};
    edges_listed(&p, false, tuple);
    CHECK(tuple[0] == 0 && tuple[1] == 1 && tuple[2] == 2 && tuple[3] == 0x0500);
    tuple[3] = 0;
    edges_listed(&p, true, tuple); /* a bottom-up FBO: v0's and v2's edges as 0x0200 and 0x0100 */
    CHECK(tuple[0] == 0 && tuple[1] == 1 && tuple[2] == 2 && tuple[3] == 0x0300);
    vs.ir.output[0].source[0].negate = 1;
    CHECK(poulsback_vertex_shader_edge_input(&vs) == -1);
    CHECK(edge_source(&c, &info, &draw, &p) == -EOPNOTSUPP);
    /* every edge of a strip or a fan is a boundary: its flags are not read */
    static const enum mesa_prim whole[] = {MESA_PRIM_TRIANGLE_STRIP, MESA_PRIM_TRIANGLE_FAN,
                                           MESA_PRIM_QUAD_STRIP};
    p.edge_data = NULL;
    for (unsigned i = 0; i < ARRAY_SIZE(whole); i++) {
        info.mode = whole[i];
        CHECK(!edge_source(&c, &info, &draw, &p) && !p.edge_data);
    }
    info.mode = MESA_PRIM_TRIANGLES;
    vs.ir.output[0].source[0].negate = 0;
    states[1].u.ve.element[0].instance_divisor = 1;
    CHECK(edge_source(&c, &info, &draw, &p) == -EOPNOTSUPP);
    states[1].u.ve.element[0].instance_divisor = 0;
    draw.index_bias = -6;
    CHECK(edge_source(&c, &info, &draw, &p) == -EOPNOTSUPP);
    draw.index_bias = -2;
    struct buffer b = {.storage = {.cpu = bytes, .bytes = 11}};
    c.vb[0].is_user_buffer = false;
    c.vb[0].buffer.resource = &b.base;
    CHECK(edge_source(&c, &info, &draw, &p) == -EOPNOTSUPP);
    b.storage.bytes = sizeof(bytes);
    CHECK(!edge_source(&c, &info, &draw, &p));
    float f[3] = {0.0f, 1.0f, -1.0f};
    states[1].u.ve.element[0] = (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32_FLOAT,
                                                             .src_stride = sizeof(float)};
    c.vb[0].is_user_buffer = true;
    c.vb[0].buffer.user = f;
    p.low = 2;
    p.high = 4;
    draw.index_bias = -2;
    CHECK(!edge_source(&c, &info, &draw, &p));
    p.first_vertex = 2;
    tuple[0] = 0;
    tuple[1] = 1;
    tuple[2] = 2;
    edges_listed(&p, false, tuple);
    CHECK(tuple[3] == 0x0600);
}

/* Use the real planner, split and stream emitter with a biased, rebased input. */
static void test_edge_index_pipeline(void)
{
    struct poulsback_context c = {0};
    struct state states[3] = {0};
    struct poulsback_vertex_shader vs = {0};
    uint8_t *flags = calloc(65540, 1);
    CHECK(flags);
    uint32_t ix[6] = {65533, 65534, 65536, 65534, 65536, 65537};
    const struct pipe_draw_info info = {
        .mode = MESA_PRIM_TRIANGLES, .index_size = 4, .has_user_indices = true, .index.user = ix};
    const struct pipe_draw_start_count_bias draw = {.count = 6, .index_bias = -1};
    c.bound[VS] = &states[0];
    c.bound[ELEMENTS] = &states[1];
    c.bound[RASTER] = &states[2];
    states[0].u.vs.gpu = &vs;
    vs.edge_flags = true;
    vs.ir.output_count = 1;
    vs.ir.output[0].location = VARYING_SLOT_EDGE;
    vs.ir.output[0].written = 1;
    vs.ir.output[0].source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 0};
    states[1].u.ve.count = 1;
    states[1].u.ve.element[0] =
        (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R8_USCALED, .src_stride = 1};
    states[2].u.raster.fill_front = states[2].u.raster.fill_back = PIPE_POLYGON_MODE_LINE;
    c.vb_count = 1;
    c.vb[0].is_user_buffer = true;
    c.vb[0].buffer.user = flags;
    flags[65532] = 1;
    flags[65533] = 0;
    flags[65535] = 1;
    flags[65536] = 1;
    struct poulsback_index_plan p, slice;
    CHECK(!poulsback_vertex_indices_prepare(&c, &info, &draw, &p));
    CHECK(p.first_vertex == 65533 && !poulsback_vertex_indices_split(&p, &info));
    for (unsigned n = 0; n < 2; ++n) {
        struct poulsback_frame_gpu_draw g = {0};
        CHECK(!poulsback_vertex_indices_slice(&p, n * 3, &slice));
        stream_left = POULSBACK_FRAME_VERTEX_BYTES;
        CHECK(!poulsback_vertex_indices_emit(&c, &slice, 1, &g));
        const uint16_t *tuple =
            (const uint16_t *)gpu_read(g.index_handle, g.index_address, 8, "edges");
        CHECK(tuple && tuple[3] == (n ? 0x0600 : 0x0500));
        free_streams();
    }
    poulsback_vertex_indices_release(&p);
    /* Non-indexed starts also rebase, then split back to original source rows. */
    const struct pipe_draw_info arrays = {.mode = MESA_PRIM_TRIANGLES};
    const struct pipe_draw_start_count_bias array_draw = {.start = 65533, .count = 6};
    flags[65533] = 0;
    flags[65534] = 1;
    flags[65535] = 1;
    flags[65536] = 1;
    flags[65537] = 0;
    flags[65538] = 1;
    CHECK(!poulsback_vertex_indices_prepare(&c, &arrays, &array_draw, &p));
    CHECK(p.first_vertex == 65533 && !poulsback_vertex_indices_split(&p, &arrays));
    for (unsigned n = 0; n < 2; ++n) {
        struct poulsback_frame_gpu_draw g = {0};
        CHECK(!poulsback_vertex_indices_slice(&p, n * 3, &slice));
        stream_left = POULSBACK_FRAME_VERTEX_BYTES;
        CHECK(!poulsback_vertex_indices_emit(&c, &slice, 1, &g));
        const uint16_t *tuple =
            (const uint16_t *)gpu_read(g.index_handle, g.index_address, 8, "edges");
        CHECK(tuple && tuple[3] == (n ? 0x0500 : 0x0600));
        free_streams();
    }
    poulsback_vertex_indices_release(&p);
    free(flags);
    free(c.index_scratch);
}

/* Every source edge flag, for both 16-bit widening and 32-bit narrowing, either way up. */
static void test_quad_edge_masks(void)
{
    for (unsigned mask = 0; mask < 32; ++mask) {
        const bool bottom_up = mask >= 16;
        uint8_t flags[4], floats[17] = {0};
        for (unsigned k = 0; k < 4; ++k) {
            flags[k] = (uint8_t)((mask >> k) & 1u);
            const float f = flags[k] ? -1.0f : 0.0f;
            memcpy(floats + 1u + 4u * k, &f, sizeof(f));
        }
        for (unsigned encoding = 0; encoding < 2; ++encoding)
            for (unsigned size = 2; size <= 4; size += 2) {
                uint32_t words[6] = {0};
                const uint32_t input[6] = {0, 1, 3, 1, 2, 3};
                for (unsigned k = 0; k < 6; ++k)
                    if (size == 2)
                        ((uint16_t *)words)[k] = (uint16_t)input[k];
                    else
                        words[k] = input[k];
                const struct poulsback_index_plan p = {.quads = true,
                                                       .output_count = 6,
                                                       .size = size,
                                                       .edge_data = encoding ? floats + 1 : flags,
                                                       .edge_stride = encoding ? 4u : 1u,
                                                       .edge_float = encoding != 0};
                edges_listed(&p, bottom_up, words);
                const uint16_t *out = (const uint16_t *)words;
                /* (v0 v1 v3): v0's edge is edge 0, v3's edge 2; (v1 v2 v3): v1's 0, v2's 1 */
                const uint16_t a =
                    edge_word((mask & 1u ? 1u : 0u) | (mask & 8u ? 4u : 0u), bottom_up);
                const uint16_t b =
                    edge_word((mask & 2u ? 1u : 0u) | (mask & 4u ? 2u : 0u), bottom_up);
                CHECK(out[0] == 0 && out[1] == 1 && out[2] == 3 && out[3] == a);
                CHECK(out[4] == 1 && out[5] == 2 && out[6] == 3 && out[7] == b);
            }
    }
}

/* Exercise source flag provenance through the real quad planner and split emitter. */
static void test_quad_edge_pipeline(void)
{
    struct poulsback_context c = {0};
    struct state states[3] = {0};
    struct poulsback_vertex_shader vs = {0};
    uint8_t *flags = calloc(65550, 1);
    CHECK(flags);
    c.bound[VS] = &states[0];
    c.bound[ELEMENTS] = &states[1];
    c.bound[RASTER] = &states[2];
    states[0].u.vs.gpu = &vs;
    vs.edge_flags = true;
    vs.ir.output_count = 1;
    vs.ir.output[0].location = VARYING_SLOT_EDGE;
    vs.ir.output[0].written = 1;
    vs.ir.output[0].source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 0};
    states[1].u.ve.count = 1;
    states[1].u.ve.element[0] =
        (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R8_USCALED, .src_stride = 1};
    states[2].u.raster.fill_front = states[2].u.raster.fill_back = PIPE_POLYGON_MODE_LINE;
    c.vb_count = 1;
    c.vb[0].is_user_buffer = true;
    c.vb[0].buffer.user = flags;
    for (unsigned mask = 0; mask < 16; ++mask)
        for (unsigned kind = 0; kind < 7; ++kind) {
            const unsigned size = kind ? (1u << ((kind - 1u) / 2u)) : 0;
            const bool user = kind && (kind & 1u);
            const uint32_t base = size == 1 ? 40u : size == 2 ? 60000u : 65533u;
            union {
                uint32_t u32[9];
                uint16_t u16[18];
                uint8_t u8[36];
            } index = {0};
            struct pipe_draw_info info = {
                .mode = MESA_PRIM_QUADS, .index_size = size, .has_user_indices = user};
            struct pipe_draw_start_count_bias draw = {
                .start = size ? 1u : base, .count = 8, .index_bias = size ? -1 : 0};
            for (unsigned i = 0; i < 8; ++i) {
                const uint32_t v = base + i;
                if (size == 1)
                    index.u8[i + 1] = (uint8_t)v;
                if (size == 2)
                    index.u16[i + 1] = (uint16_t)v;
                if (size == 4)
                    index.u32[i + 1] = v;
                const unsigned f = i < 4 ? mask : mask ^ 15u;
                flags[v - (size ? 1u : 0u)] = (uint8_t)((f >> (i % 4u)) & 1u);
            }
            struct buffer ib = {.storage = {.cpu = (uint8_t *)&index, .bytes = sizeof(index)}};
            struct buffer vb = {.storage = {.cpu = flags, .bytes = 65550}};
            c.vb[0].is_user_buffer = !kind || user;
            if (c.vb[0].is_user_buffer)
                c.vb[0].buffer.user = flags;
            else
                c.vb[0].buffer.resource = &vb.base;
            if (size && user)
                info.index.user = &index;
            if (size && !user)
                info.index.resource = &ib.base;
            struct poulsback_index_plan p, slice;
            CHECK(!poulsback_vertex_indices_prepare(&c, &info, &draw, &p));
            CHECK(p.quads && p.edge_data && !poulsback_vertex_indices_split(&p, &info));
            for (unsigned q = 0; q < 2; ++q) {
                struct poulsback_frame_gpu_draw g = {0};
                CHECK(!poulsback_vertex_indices_slice(&p, q * 6, &slice));
                stream_left = POULSBACK_FRAME_VERTEX_BYTES;
                CHECK(!poulsback_vertex_indices_emit(&c, &slice, 1, &g));
                const uint16_t *o =
                    (const uint16_t *)gpu_read(g.index_handle, g.index_address, 16, "quad-edges");
                const unsigned f = q ? mask ^ 15u : mask;
                const uint16_t a = (uint16_t)(((f & 1u) ? 0x100u : 0u) | ((f & 8u) ? 0x400u : 0u));
                const uint16_t b = (uint16_t)(((f & 2u) ? 0x100u : 0u) | ((f & 4u) ? 0x200u : 0u));
                const uint32_t v = base + 4u * q;
                CHECK(o && o[0] + slice.first_vertex == v && o[1] + slice.first_vertex == v + 1u &&
                      o[2] + slice.first_vertex == v + 3u && o[3] == a);
                CHECK(o[4] + slice.first_vertex == v + 1u && o[5] + slice.first_vertex == v + 2u &&
                      o[6] + slice.first_vertex == v + 3u && o[7] == b);
                CHECK(!g.index32);
                free_streams();
            }
            poulsback_vertex_indices_release(&p);
            if (kind && !user) {
                vb.storage.bytes = base + 6u;
                CHECK(poulsback_vertex_indices_prepare(&c, &info, &draw, &p) == -EOPNOTSUPP);
            }
        }
    /* Filled quads keep their ordinary non-edge path even with an edge input. */
    states[2].u.raster.fill_front = states[2].u.raster.fill_back = PIPE_POLYGON_MODE_FILL;
    c.vb[0].is_user_buffer = true;
    c.vb[0].buffer.user = flags;
    const struct pipe_draw_info fill = {.mode = MESA_PRIM_QUADS};
    const struct pipe_draw_start_count_bias draw = {.count = 4};
    struct poulsback_index_plan p;
    CHECK(!poulsback_vertex_indices_prepare(&c, &fill, &draw, &p));
    CHECK(!p.edges && !p.quads && !p.edge_data);
    poulsback_vertex_indices_release(&p);
    free(flags);
    free(c.index_scratch);
}

/* The default true edge flag also hides only fan diagonals, either way up. */
static void test_polygon_default_masks(void)
{
    for (unsigned n = 0; n < 16; ++n) {
        const unsigned triangles = 1u + n % 4u, size = n & 4u ? 4u : 2u;
        const bool bottom_up = n >= 8;
        uint32_t words[12] = {0};
        for (unsigned t = 0; t < triangles; ++t)
            for (unsigned k = 0; k < 3; ++k)
                if (size == 2)
                    ((uint16_t *)words)[3u * t + k] = (uint16_t)(3u * t + k);
                else
                    words[3u * t + k] = 3u * t + k;
        const struct poulsback_index_plan p = {.polygon = true,
                                               .polygon_triangles = triangles,
                                               .output_count = triangles * 3u,
                                               .size = size};
        edges_listed(&p, bottom_up, words);
        const uint16_t *out = (const uint16_t *)words;
        for (unsigned t = 0; t < triangles; ++t) {
            const uint16_t want =
                edge_word(1u | (t == 0 ? 4u : 0u) | (t + 1u == triangles ? 2u : 0u), bottom_up);
            CHECK(out[4u * t] == 3u * t && out[4u * t + 1] == 3u * t + 1u &&
                  out[4u * t + 2] == 3u * t + 2u && out[4u * t + 3] == want);
        }
    }
}

/* Every edge combination, source index format, rebasing and split position. */
static void test_polygon_edge_pipeline(void)
{
    struct poulsback_context c = {0};
    struct state states[3] = {0};
    struct poulsback_vertex_shader vs = {0};
    uint8_t *flags = calloc(65550, 1);
    CHECK(flags);
    c.bound[VS] = &states[0];
    c.bound[ELEMENTS] = &states[1];
    c.bound[RASTER] = &states[2];
    states[0].u.vs.gpu = &vs;
    vs.edge_flags = true;
    vs.ir.output_count = 1;
    vs.ir.output[0].location = VARYING_SLOT_EDGE;
    vs.ir.output[0].written = 1;
    vs.ir.output[0].source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 0};
    states[1].u.ve.count = 1;
    states[1].u.ve.element[0] =
        (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R8_USCALED, .src_stride = 1};
    states[2].u.raster.fill_front = states[2].u.raster.fill_back = PIPE_POLYGON_MODE_LINE;
    c.vb_count = 1;
    c.vb[0].is_user_buffer = true;
    c.vb[0].buffer.user = flags;
    for (unsigned vertices = 3; vertices <= 6; ++vertices)
        for (unsigned mask = 0; mask < (1u << vertices); ++mask)
            for (unsigned kind = 0; kind < 7; ++kind) {
                const unsigned size = kind ? (1u << ((kind - 1u) / 2u)) : 0;
                const bool user = kind && (kind & 1u);
                const uint32_t base = size == 1 ? 40u : size == 2 ? 60000u : 65533u;
                union {
                    uint32_t u32[9];
                    uint16_t u16[18];
                    uint8_t u8[36];
                } index = {0};
                struct pipe_draw_info info = {
                    .mode = MESA_PRIM_POLYGON, .index_size = size, .has_user_indices = user};
                struct pipe_draw_start_count_bias draw = {
                    .start = size ? 1u : base, .count = vertices, .index_bias = size ? -1 : 0};
                for (unsigned i = 0; i < vertices; ++i) {
                    const uint32_t v = base + i;
                    if (size == 1)
                        index.u8[i + 1] = (uint8_t)v;
                    if (size == 2)
                        index.u16[i + 1] = (uint16_t)v;
                    if (size == 4)
                        index.u32[i + 1] = v;
                    flags[v - (size ? 1u : 0u)] = (uint8_t)((mask >> i) & 1u);
                }
                struct buffer ib = {.storage = {.cpu = (uint8_t *)&index, .bytes = sizeof(index)}};
                struct buffer vb = {.storage = {.cpu = flags, .bytes = 65550}};
                c.vb[0].is_user_buffer = !kind || user;
                if (c.vb[0].is_user_buffer)
                    c.vb[0].buffer.user = flags;
                else
                    c.vb[0].buffer.resource = &vb.base;
                if (size && user)
                    info.index.user = &index;
                if (size && !user)
                    info.index.resource = &ib.base;
                struct poulsback_index_plan p, slice;
                CHECK(!poulsback_vertex_indices_prepare(&c, &info, &draw, &p));
                CHECK(p.polygon && p.edge_data);
                if (vertices > 3) {
                    CHECK(!poulsback_vertex_indices_split(&p, &info));
                    p.limit = 3;
                }
                for (unsigned q = 0; q < vertices - 2u; ++q) {
                    struct poulsback_frame_gpu_draw g = {0};
                    CHECK(!poulsback_vertex_indices_slice(&p, q * 3, &slice));
                    stream_left = POULSBACK_FRAME_VERTEX_BYTES;
                    CHECK(!poulsback_vertex_indices_emit(&c, &slice, 1, &g));
                    const uint16_t *o = (const uint16_t *)gpu_read(g.index_handle, g.index_address,
                                                                   8, "polygon-edges");
                    const uint32_t v = base + q + 1u;
                    const uint16_t want =
                        (uint16_t)(((mask & (1u << (q + 1u))) ? 0x100u : 0u) |
                                   ((q == 0 && (mask & 1u)) ? 0x400u : 0u) |
                                   ((q == vertices - 3u && (mask & (1u << (vertices - 1u))))
                                        ? 0x200u
                                        : 0u));
                    CHECK(o && o[0] + slice.first_vertex == v &&
                          o[1] + slice.first_vertex == v + 1u &&
                          o[2] + slice.first_vertex == base && o[3] == want);
                    CHECK(!g.index32);
                    free_streams();
                }
                poulsback_vertex_indices_release(&p);
                if (kind && !user) {
                    vb.storage.bytes = base - 1u;
                    CHECK(poulsback_vertex_indices_prepare(&c, &info, &draw, &p) == -EOPNOTSUPP);
                }
            }
    /* Filled polygons keep their ordinary non-edge path even with an edge input. */
    states[2].u.raster.fill_front = states[2].u.raster.fill_back = PIPE_POLYGON_MODE_FILL;
    c.vb[0].is_user_buffer = true;
    c.vb[0].buffer.user = flags;
    const struct pipe_draw_info fill = {.mode = MESA_PRIM_POLYGON};
    const struct pipe_draw_start_count_bias draw = {.count = 4};
    struct poulsback_index_plan p;
    CHECK(!poulsback_vertex_indices_prepare(&c, &fill, &draw, &p));
    CHECK(!p.edges && !p.polygon && !p.edge_data);
    poulsback_vertex_indices_release(&p);
    /* Both directions, both hidden non-fill modes, and both winding choices
     * retain the ordinary filled-quad/polygon index path. */
    for (unsigned side = 0; side < 2; ++side)
        for (unsigned point = 0; point < 2; ++point)
            for (unsigned cw = 0; cw < 2; ++cw)
                for (unsigned quad = 0; quad < 2; ++quad) {
                    struct pipe_rasterizer_state *r = &states[2].u.raster;
                    r->fill_front =
                        side ? PIPE_POLYGON_MODE_FILL
                             : (point ? PIPE_POLYGON_MODE_POINT : PIPE_POLYGON_MODE_LINE);
                    r->fill_back = side ? (point ? PIPE_POLYGON_MODE_POINT : PIPE_POLYGON_MODE_LINE)
                                        : PIPE_POLYGON_MODE_FILL;
                    r->cull_face = side ? PIPE_FACE_BACK : PIPE_FACE_FRONT;
                    r->front_ccw = cw;
                    struct pipe_draw_info info = {.mode =
                                                      quad ? MESA_PRIM_QUADS : MESA_PRIM_POLYGON};
                    CHECK(!poulsback_vertex_indices_prepare(&c, &info, &draw, &p));
                    CHECK(!p.edges && !p.polygon && !p.quads && !p.edge_data);
                    poulsback_vertex_indices_release(&p);
                }
    free(flags);
    free(c.index_scratch);
}

/* The emitted flags follow the draw's viewport: the window and a part of it (top-down, Sy < 0)
 * keep the identity map, a bottom-up FBO and a part of it (Sy > 0) the measured rotation, for a
 * glEdgeFlag triangle (v1's flag false), a quad and a 5-vertex polygon of true flags, whole and
 * as one-primitive slices of a split plan. An SGX545 has the identity map in both. */
static void test_edge_viewports(void)
{
    struct poulsback_context c = {0};
    struct state states[3] = {0};
    struct poulsback_vertex_shader vs = {0};
    uint8_t flags[5] = {1, 1, 1, 1, 1};
    c.bound[VS] = &states[0];
    c.bound[ELEMENTS] = &states[1];
    c.bound[RASTER] = &states[2];
    states[0].u.vs.gpu = &vs;
    vs.edge_flags = true;
    vs.ir.output_count = 1;
    vs.ir.output[0].location = VARYING_SLOT_EDGE;
    vs.ir.output[0].written = 1;
    vs.ir.output[0].source[0] = (struct sgx535_vertex_source){SGX535_VERTEX_ATTRIBUTE, 0, 0, 0};
    states[1].u.ve.count = 1;
    states[1].u.ve.element[0] =
        (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R8_USCALED, .src_stride = 1};
    states[2].u.raster.fill_front = states[2].u.raster.fill_back = PIPE_POLYGON_MODE_LINE;
    c.vb_count = 1;
    c.vb[0].is_user_buffer = true;
    c.vb[0].buffer.user = flags;
    c.fb.width = c.fb.height = 64;
    c.viewport.scale[0] = c.viewport.translate[0] = 32;
    c.viewport.scale[2] = c.viewport.translate[2] = 0.5f;
    /* viewport y: the whole window (no MTE words), its upper half, an FBO, its lower half */
    static const struct {
        float scale, translate;
        bool bottom_up;
    } views[] = {{-32, 32, false}, {-16, 16, false}, {32, 32, true}, {16, 16, true}};
    static const struct {
        enum mesa_prim mode;
        unsigned count, triangles, edges[3]; /* each triangle's edges k (bit k) */
    } draws[] = {{MESA_PRIM_TRIANGLES, 3, 1, {5}},
                 {MESA_PRIM_QUADS, 4, 2, {5, 3}},
                 {MESA_PRIM_POLYGON, 5, 3, {5, 1, 3}}};
    for (unsigned at_view = 0; at_view < 2 * ARRAY_SIZE(views); ++at_view)
        for (unsigned d = 0; d < ARRAY_SIZE(draws); ++d) {
            const unsigned v = at_view % ARRAY_SIZE(views);
            c.core = at_view < ARRAY_SIZE(views) ? SGX_USE_SGX535 : SGX_USE_SGX545;
            const bool turned = views[v].bottom_up && c.core == SGX_USE_SGX535;
            c.viewport.scale[1] = views[v].scale, c.viewport.translate[1] = views[v].translate;
            flags[1] = draws[d].mode != MESA_PRIM_TRIANGLES;
            const struct pipe_draw_info info = {.mode = draws[d].mode};
            const struct pipe_draw_start_count_bias draw = {.count = draws[d].count};
            struct poulsback_index_plan p;
            struct poulsback_frame_gpu_draw g = {0};
            stream_left = POULSBACK_FRAME_VERTEX_BYTES;
            CHECK(!poulsback_vertex_indices_prepare(&c, &info, &draw, &p) && p.edge_data);
            CHECK(!poulsback_vertex_indices_emit(&c, &p, 1, &g));
            const unsigned n = draws[d].triangles;
            const uint16_t *o = (const uint16_t *)gpu_read(g.index_handle, g.index_address,
                                                           (size_t)n * 8u, "viewport-edges");
            CHECK(o && g.edges && g.count == n * 4u);
            for (unsigned t = 0; t < n; ++t)
                CHECK(o[4u * t + 3u] == edge_word(draws[d].edges[t], turned));
            free_streams();
            /* the split plan's slices: each emitted on its own, each under the same viewport */
            const uint32_t per = draws[d].mode == MESA_PRIM_QUADS ? 6u : 3u;
            CHECK(!indices_canonical_once(&p, &info) && p.canonical);
            p.limit = per;
            for (uint32_t at = 0; at < n * 3u; at += per) {
                struct poulsback_index_plan slice;
                struct poulsback_frame_gpu_draw h = {0};
                CHECK(!poulsback_vertex_indices_slice(&p, at, &slice));
                stream_left = POULSBACK_FRAME_VERTEX_BYTES;
                CHECK(!poulsback_vertex_indices_emit(&c, &slice, 1, &h));
                const uint16_t *q = (const uint16_t *)gpu_read(
                    h.index_handle, h.index_address, per / 3u * 8u, "viewport-slice-edges");
                CHECK(q && h.count == per / 3u * 4u);
                for (uint32_t t = 0; t < per / 3u; ++t)
                    CHECK(q[4u * t + 3u] == edge_word(draws[d].edges[at / 3u + t], turned));
                free_streams();
            }
            poulsback_vertex_indices_release(&p);
        }
    free(c.index_scratch);
}

/* Pair slicing retains each source primitive and its edge boundary. */
static void test_ordered_face_pairs(void)
{
    struct poulsback_context c = {0};
    struct state raster = {0};
    c.bound[RASTER] = &raster;
    raster.u.raster.fill_front = PIPE_POLYGON_MODE_FILL;
    raster.u.raster.fill_back = PIPE_POLYGON_MODE_LINE;
    const enum mesa_prim modes[] = {MESA_PRIM_TRIANGLES, MESA_PRIM_TRIANGLE_STRIP, MESA_PRIM_QUADS,
                                    MESA_PRIM_QUAD_STRIP, MESA_PRIM_POLYGON};
    const unsigned counts[] = {9, 5, 8, 8, 6};
    const unsigned whole[] = {3, 3, 6, 6, 12};
    for (unsigned k = 0; k < ARRAY_SIZE(modes); ++k) {
        const struct pipe_draw_info info = {.mode = modes[k]};
        const struct pipe_draw_start_count_bias draw = {.count = counts[k]};
        struct poulsback_index_plan p, slice;
        CHECK(!poulsback_vertex_indices_prepare(&c, &info, &draw, &p));
        CHECK(!poulsback_vertex_indices_per_primitive(&p, &info));
        CHECK(p.canonical && p.limit == whole[k]);
        unsigned seen = 0;
        for (uint32_t off = 0; off < p.count; off += slice.count) {
            struct poulsback_frame_gpu_draw g = {0};
            CHECK(!poulsback_vertex_indices_slice(&p, off, &slice));
            CHECK(slice.count == whole[k]);
            stream_left = POULSBACK_FRAME_VERTEX_BYTES;
            CHECK(!poulsback_vertex_indices_emit(&c, &slice, 1, &g));
            const uint16_t *out = (const uint16_t *)gpu_read(g.index_handle, g.index_address,
                                                             g.count * 2u, "pair-edges");
            CHECK(out && g.edges && g.count == slice.count / 3u * 4u);
            for (unsigned t = 0; t < slice.count / 3u; ++t) {
                for (unsigned v = 0; v < 3; ++v)
                    CHECK(out[4u * t + v] + slice.first_vertex == p.canonical[off + 3u * t + v]);
                uint16_t flags = 0x0700u;
                if (modes[k] == MESA_PRIM_QUADS || modes[k] == MESA_PRIM_QUAD_STRIP)
                    flags = t ? 0x0300u : 0x0500u;
                if (modes[k] == MESA_PRIM_POLYGON)
                    flags = (uint16_t)(0x0100u | (t == 0 ? 0x0400u : 0u) |
                                       (t + 1u == slice.count / 3u ? 0x0200u : 0u));
                CHECK(out[4u * t + 3] == flags);
            }
            seen += slice.count;
            free_streams();
        }
        CHECK(seen == p.count);
        poulsback_vertex_indices_release(&p);
    }
    /* An aggregate edge list may exceed a frame although one pair fits. */
    const unsigned count = 3u * (POULSBACK_FRAME_VERTEX_BYTES / 8u + 1u);
    uint16_t *large = malloc(count * sizeof(*large));
    CHECK(large);
    for (unsigned i = 0; i < count; ++i)
        large[i] = (uint16_t)(i % 3u);
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES,
                                        .index_size = 2,
                                        .has_user_indices = true,
                                        .index.user = large};
    const struct pipe_draw_start_count_bias draw = {.count = count};
    struct poulsback_index_plan p, slice;
    const struct pipe_draw_start_count_bias fits = {.count = count - 3u};
    CHECK(!poulsback_vertex_indices_prepare(&c, &info, &fits, &p));
    CHECK(p.stream_bytes == POULSBACK_FRAME_VERTEX_BYTES);
    poulsback_vertex_indices_release(&p);
    CHECK(poulsback_vertex_indices_prepare(&c, &info, &draw, &p) == -E2BIG);
    CHECK(!poulsback_vertex_indices_per_primitive(&p, &info));
    CHECK(p.count == count && p.limit == 3);
    CHECK(!poulsback_vertex_indices_slice(&p, count - 3, &slice) && slice.count == 3);
    poulsback_vertex_indices_release(&p);
    free(large);
    free(c.index_scratch);
}

/* ---- one draw_vbo call's sub-draws as one list ---- */
struct list_read {
    uint32_t count;
    bool index32, points, lines;
    uint32_t value[1024], id[1024];
};
/* Plan P drawn as gpu_operation draws one list: appends to OUT each index the GPU reads and
 * the vertex id its element 0 fetches there. */
static void read_list(struct poulsback_context *c, const struct pipe_draw_info *info, int32_t bias,
                      const struct poulsback_index_plan *p, struct list_read *out)
{
    struct poulsback_vertex_plan inputs;
    struct poulsback_frame_gpu_draw g;
    memset(&g, 0, sizeof(g));
    stream_left = POULSBACK_FRAME_VERTEX_BYTES;
    c->buffers_in_parts = &in_parts;
    CHECK(p->high <= 0xffffu && !p->first_vertex && !p->gather);
    CHECK(!poulsback_vertex_elements_prepare(c, info->index_size ? bias : 0, p->low, p->high, 0,
                                             NULL, 0, 0, 0, NULL, &inputs));
    g.element_count = inputs.element_count;
    memcpy(g.element, inputs.element, g.element_count * sizeof(*g.element));
    if (p->direct) {
        struct poulsback_resource_gpu buffer;
        CHECK(!poulsback_resource_buffer_peek(p->resource, &buffer));
        g.index_handle = buffer.handle;
        g.index_address = buffer.gpu_va + (uint64_t)p->start * p->size;
    }
    CHECK(!poulsback_vertex_indices_emit(c, p, 1, &g));
    CHECK(!poulsback_vertex_elements_emit(c, &inputs, 1, &g));
    CHECK(!out->count ||
          (out->index32 == g.index32 && out->points == g.points && out->lines == g.lines));
    out->index32 = g.index32, out->points = g.points, out->lines = g.lines;
    const unsigned isz = g.index32 ? 4u : 2u;
    const uint8_t *ix = gpu_read(g.index_handle, g.index_address, (size_t)g.count * isz, "indices");
    CHECK(ix && out->count + g.count <= ARRAY_SIZE(out->value));
    for (uint32_t i = 0; i < g.count; ++i, ++out->count) {
        uint32_t v = 0;
        memcpy(&v, ix + (size_t)i * isz, isz);
        const struct poulsback_frame_gpu_element *e = &g.element[0];
        const uint8_t *q = gpu_read(e->handle, e->address + (uint64_t)v * e->stride, 4, "vertex");
        CHECK(q);
        out->value[out->count] = v;
        out->id[out->count] = (uint32_t)id_of(q);
    }
    poulsback_vertex_elements_release(&inputs);
    free_streams();
}
/* COUNT trimmed to the whole primitives of MODE (0 when none). */
static unsigned whole_count(enum mesa_prim mode, unsigned count)
{
    return u_trim_pipe_prim(mode, &count) ? count : 0;
}
/* gpu_draw's run from DRAWS[0]: each sub-draw prepared once and joined while one list takes it,
 * the indexed ones of DRAWS[0]'s bias. Returns the sub-draws the run covers (empty and incomplete
 * ones join); the one that ends it is not among them. */
static uint32_t join_run(struct poulsback_context *c, const struct pipe_draw_info *info,
                         const struct pipe_draw_start_count_bias *draws, uint32_t n,
                         struct poulsback_index_plan parts[POULSBACK_MERGE_PARTS],
                         struct poulsback_index_plan *run)
{
    uint32_t k = 0;
    *run = (struct poulsback_index_plan){.parts = parts};
    for (; k < n; ++k) {
        struct poulsback_index_plan q;
        if (!draws[k].count)
            continue;
        const int e = poulsback_vertex_indices_prepare(c, info, &draws[k], &q);
        if (e == 1)
            continue;
        if (e || (info->index_size && draws[k].index_bias != draws[0].index_bias) ||
            !poulsback_vertex_indices_join(run, &q)) {
            poulsback_vertex_indices_release(&q);
            break;
        }
    }
    return k;
}
/* A flat draw whose colour element is equal within every primitive keeps the plan prepare made
 * (no canonical list, no gather): a strip, fan, quad or polygon with one colour per primitive,
 * indexed or not, and a current colour (stride 0) or an instanced one without a scan. One corner
 * that differs takes the replication; points never do. */
static void test_flat_skip(void)
{
    enum { ROWS = 12 };
    struct poulsback_context *c = calloc(1, sizeof(*c));
    struct state raster = {.kind = RASTER}, ve = {.kind = ELEMENTS};
    static float position[ROWS][2], colour[ROWS];
    static const uint16_t index_words[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    CHECK(c);
    c->bound[RASTER] = &raster;
    c->bound[ELEMENTS] = &ve;
    ve.u.ve.count = 2;
    ve.u.ve.element[0] = (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32_FLOAT,
                                                      .src_stride = sizeof(position[0])};
    ve.u.ve.element[1] = (struct pipe_vertex_element){.vertex_buffer_index = 1,
                                                      .src_format = PIPE_FORMAT_R32_FLOAT,
                                                      .src_stride = sizeof(colour[0])};
    ve.u.ve.bytes[0] = sizeof(position[0]), ve.u.ve.bytes[1] = sizeof(colour[0]);
    ve.u.ve.components[0] = ve.u.ve.components[1] = 4;
    c->vb_count = 2;
    c->vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = position};
    c->vb[1] = (struct pipe_vertex_buffer){.is_user_buffer = true, .buffer.user = colour};
    for (unsigned v = 0; v < ROWS; v++)
        position[v][0] = (float)v, position[v][1] = (float)(v * 3u);
    static const struct {
        enum mesa_prim mode;
        unsigned count;
        /* the colour of row v when the colours are equal within each primitive */
        unsigned group;
    } forms[] = {
        {MESA_PRIM_TRIANGLES, 12, 3},      {MESA_PRIM_LINES, 12, 2},
        {MESA_PRIM_QUADS, 12, 4},          {MESA_PRIM_POLYGON, 7, 12},
        {MESA_PRIM_TRIANGLE_STRIP, 6, 12}, {MESA_PRIM_TRIANGLE_FAN, 6, 12},
        {MESA_PRIM_LINE_LOOP, 5, 12},
    };
    for (unsigned f = 0; f < ARRAY_SIZE(forms); f++)
        for (unsigned indexed = 0; indexed < 2; indexed++)
            for (unsigned pv = 0; pv < 2; pv++) {
                const struct pipe_draw_info info = {.mode = forms[f].mode,
                                                    .index_size = indexed ? 2 : 0,
                                                    .has_user_indices = indexed,
                                                    .index.user = indexed ? index_words : NULL};
                const struct pipe_draw_start_count_bias draw = {0, forms[f].count, 0};
                raster.u.raster.flatshade_first = pv;
                snprintf(case_text, sizeof(case_text), "flat skip mode %u indexed %u pv %u",
                         forms[f].mode, indexed, pv);
                for (unsigned v = 0; v < ROWS; v++)
                    colour[v] = (float)(v / forms[f].group);
                struct poulsback_index_plan prepared, p;
                CHECK(!poulsback_vertex_indices_prepare(c, &info, &draw, &prepared));
                CHECK(!poulsback_vertex_indices_prepare(c, &info, &draw, &p));
                CHECK(!poulsback_vertex_indices_flat(c, &info, &draw, &p, 2u));
                CHECK(!p.canonical && !p.provoking && p.size == prepared.size &&
                      p.direct == prepared.direct && p.sequence == prepared.sequence);
                /* the colour inputs a current value or an instance's: no list at all */
                ve.u.ve.element[1].src_stride = 0;
                CHECK(!poulsback_vertex_indices_flat(c, &info, &draw, &p, 2u));
                CHECK(!p.canonical && !p.provoking);
                ve.u.ve.element[1].src_stride = sizeof(colour[0]);
                ve.u.ve.element[1].instance_divisor = 1;
                CHECK(!poulsback_vertex_indices_flat(c, &info, &draw, &p, 2u));
                CHECK(!p.canonical && !p.provoking);
                ve.u.ve.element[1].instance_divisor = 0;
                /* the position element is not a colour input: it differs everywhere */
                CHECK(!poulsback_vertex_indices_flat(c, &info, &draw, &p, 0u));
                CHECK(!p.canonical && !p.provoking);
                /* one corner of the first primitive differs */
                colour[1] += 0.5f;
                CHECK(!poulsback_vertex_indices_flat(c, &info, &draw, &p, 2u));
                CHECK(p.canonical && p.provoking == 2u && p.size == 4);
                colour[1] -= 0.5f;
                poulsback_vertex_indices_release(&p);
                poulsback_vertex_indices_release(&prepared);
            }
    /* points keep their plan, polygon mode LINE takes the provoking corners as FILL does */
    for (unsigned v = 0; v < ROWS; v++)
        colour[v] = (float)v;
    for (unsigned k = 0; k < 2; k++) {
        const struct pipe_draw_info info = {.mode = k ? MESA_PRIM_TRIANGLES : MESA_PRIM_POINTS};
        const struct pipe_draw_start_count_bias draw = {0, 6, 0};
        raster.u.raster.fill_front = raster.u.raster.fill_back =
            k ? PIPE_POLYGON_MODE_LINE : PIPE_POLYGON_MODE_FILL;
        struct poulsback_index_plan p;
        CHECK(!poulsback_vertex_indices_prepare(c, &info, &draw, &p));
        CHECK(!poulsback_vertex_indices_flat(c, &info, &draw, &p, 2u));
        CHECK(!p.canonical == !k && p.provoking == (k ? 2u : 0));
        poulsback_vertex_indices_release(&p);
    }
    free(c->index_scratch);
    free(c);
}

/* A run of sub-draws gives the GPU what the sub-draws one by one give it, list after list: the
 * same index values at the same index size, the same primitive type, the same vertex fetched at
 * each, for every primitive type, both provoking conventions, arrays at odd and even starts
 * (a strip's winding) and 8-, 16- and 32-bit user and buffer indices with a bias, vertices in a
 * buffer or user memory; empty sub-draws join. A run ends where a part would need what one list
 * cannot give: another bias, another index size, a rebase, canonical scratch, more than
 * POULSBACK_FRAME_SEQUENCE indices, a row none of its parts fetches, or more than
 * POULSBACK_MERGE_PARTS parts. */
static void test_merged_lists(const enum mesa_prim *modes, unsigned mode_count)
{
    enum { ROWS = 64, INDICES = 64 };
    static const unsigned raw[] = {4, 5, 0, 7, 3, 6, 9, 8};
    struct poulsback_context *c = calloc(1, sizeof(*c));
    struct state raster = {.kind = RASTER}, ve = {.kind = ELEMENTS};
    static float rows[ROWS + 8][2];
    static uint8_t index_bytes[INDICES * 4];
    struct buffer vbo = {0}, ibo = {0};
    CHECK(c);
    c->bound[RASTER] = &raster;
    c->bound[ELEMENTS] = &ve;
    c->row_uploader = (struct u_upload_mgr *)&screen;
    ve.u.ve.count = 1;
    ve.u.ve.element[0] = (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32_FLOAT,
                                                      .src_stride = sizeof(rows[0])};
    ve.u.ve.components[0] = 4;
    ve.u.ve.bytes[0] = sizeof(rows[0]);
    for (unsigned v = 0; v < ARRAY_SIZE(rows); ++v)
        rows[v][0] = (float)v, rows[v][1] = (float)(v * 3u + 1u);
    vbo.storage = (struct poulsback_resource_gpu){next_handle++, next_va, sizeof(rows), rows};
    next_va += 0x10000u;
    add_alloc(vbo.storage.handle, vbo.storage.gpu_va, sizeof(rows), rows, false);
    ibo.storage =
        (struct poulsback_resource_gpu){next_handle++, next_va, sizeof(index_bytes), index_bytes};
    next_va += 0x10000u;
    add_alloc(ibo.storage.handle, ibo.storage.gpu_va, sizeof(index_bytes), index_bytes, false);
    c->vb_count = 1;
    unsigned runs = 0;
    for (unsigned m = 0; m < mode_count; ++m)
        for (unsigned s = 0; s < ARRAY_SIZE(sources); ++s)
            for (unsigned variant = 0; variant < 4 && !sources[s].wide && !sources[s].misaligned;
                 ++variant) {
                const struct source *x = &sources[s];
                const bool user_rows = variant & 1u;
                raster.u.raster.flatshade_first = variant >> 1;
                c->vb[0] = (struct pipe_vertex_buffer){.is_user_buffer = user_rows};
                if (user_rows)
                    c->vb[0].buffer.user = rows;
                else
                    c->vb[0].buffer.resource = &vbo.base;
                /* rows 0 and 36 lead the indices: the first part spans every row the run does */
                for (unsigned j = 0; j < INDICES; ++j) {
                    const uint32_t v = j < 2 ? j * 36u : (j * 7u + 3u) % 37u;
                    memcpy(index_bytes + j * x->size, &v, x->size);
                }
                struct pipe_draw_info info = {.mode = modes[m],
                                              .index_size = x->size,
                                              .has_user_indices = x->size && x->user,
                                              .instance_count = 1};
                if (x->size && x->user)
                    info.index.user = index_bytes;
                else if (x->size)
                    info.index.resource = &ibo.base;
                struct pipe_draw_start_count_bias draws[ARRAY_SIZE(raw)];
                unsigned start = x->size ? 0 : 1;
                for (unsigned i = 0; i < ARRAY_SIZE(raw); ++i) {
                    draws[i] = (struct pipe_draw_start_count_bias){
                        start, whole_count(modes[m], raw[i]), x->size ? 3 : 0};
                    start += draws[i].count;
                }
                snprintf(case_text, sizeof(case_text), "merged mode %u isz %u%s pv%u rows %s",
                         modes[m], x->size, x->user ? " user" : "", variant >> 1,
                         user_rows ? "user" : "bo");
                static struct list_read separate, merged;
                memset(&separate, 0, sizeof(separate));
                memset(&merged, 0, sizeof(merged));
                for (unsigned i = 0; i < ARRAY_SIZE(raw); ++i) {
                    struct poulsback_index_plan q;
                    if (!draws[i].count)
                        continue;
                    CHECK(!poulsback_vertex_indices_prepare(c, &info, &draws[i], &q));
                    read_list(c, &info, draws[i].index_bias, &q, &separate);
                    poulsback_vertex_indices_release(&q);
                }
                struct poulsback_index_plan parts[POULSBACK_MERGE_PARTS], run;
                CHECK(join_run(c, &info, draws, ARRAY_SIZE(raw), parts, &run) == ARRAY_SIZE(raw));
                CHECK(run.parts == parts && run.count == separate.count && !run.sequence &&
                      !run.direct && !run.canonical && !run.edges);
                read_list(c, &info, draws[0].index_bias, &run, &merged);
                CHECK(merged.count == separate.count && merged.index32 == separate.index32 &&
                      merged.points == separate.points && merged.lines == separate.lines);
                CHECK(!memcmp(merged.value, separate.value, merged.count * sizeof(uint32_t)));
                CHECK(!memcmp(merged.id, separate.id, merged.count * sizeof(uint32_t)));
                for (uint32_t i = 0; i < merged.count; ++i) /* the bias reached the fetch */
                    CHECK(merged.id[i] == merged.value[i] + draws[0].index_bias);
                runs++;
            }
    CHECK(runs == mode_count * 7u * 4u); /* arrays and the six aligned 16-bit-reach sources */
    remove_alloc(vbo.storage.handle);
    remove_alloc(ibo.storage.handle);

    /* where a run ends: the sub-draws it covers, its parts, its indices */
    struct poulsback_index_plan parts[POULSBACK_MERGE_PARTS], run;
    struct pipe_draw_info arrays = {.mode = MESA_PRIM_TRIANGLES};
    struct pipe_draw_start_count_bias d[40];
    const struct {
        enum mesa_prim mode;
        unsigned n, taken, part_count, count;
        struct pipe_draw_start_count_bias draw[4];
    } ends[] = {
        /* an index size of four bytes from a start that reaches 0xfffe */
        {MESA_PRIM_TRIANGLES, 2, 1, 1, 6, {{65526, 6}, {65532, 3}}},
        /* a rebase: rows past 16 bits */
        {MESA_PRIM_TRIANGLES, 2, 1, 1, 3, {{65530, 3}, {65533, 6}}},
        /* a gap of rows no part fetches */
        {MESA_PRIM_TRIANGLES, 2, 1, 1, 3, {{0, 3}, {100, 3}}},
        /* more than POULSBACK_FRAME_SEQUENCE indices: 30,000 + 30,000 + 6,000 */
        {MESA_PRIM_QUADS, 3, 2, 2, 60000, {{0, 20000}, {20000, 20000}, {40000, 4000}}},
        /* empty and incomplete sub-draws join a run */
        {MESA_PRIM_TRIANGLES, 4, 4, 2, 6, {{0, 3}, {3, 0}, {3, 1}, {3, 3}}},
        /* a run of one part (gpu_draw draws it alone) */
        {MESA_PRIM_TRIANGLES, 2, 2, 1, 3, {{0, 3}, {3, 1}}},
    };
    raster.u.raster.flatshade_first = false;
    for (unsigned k = 0; k < ARRAY_SIZE(ends); ++k) {
        arrays.mode = ends[k].mode;
        CHECK(join_run(c, &arrays, ends[k].draw, ends[k].n, parts, &run) == ends[k].taken);
        CHECK(run.part_count == ends[k].part_count && run.count == ends[k].count &&
              run.stream_bytes == run.count * 2u && run.size == 2);
    }
    /* at most POULSBACK_MERGE_PARTS parts */
    arrays.mode = MESA_PRIM_TRIANGLES;
    for (unsigned i = 0; i < ARRAY_SIZE(d); ++i)
        d[i] = (struct pipe_draw_start_count_bias){3u * i, 3};
    CHECK(join_run(c, &arrays, d, ARRAY_SIZE(d), parts, &run) == POULSBACK_MERGE_PARTS &&
          run.part_count == POULSBACK_MERGE_PARTS && run.low == 0 &&
          run.high == 3u * POULSBACK_MERGE_PARTS - 1u);
    /* indexed: another bias ends the run; misaligned user indices take canonical scratch */
    static uint16_t words[10] = {0, 1, 2, 2, 1, 0, 0, 2, 1};
    struct pipe_draw_info indexed = {.mode = MESA_PRIM_TRIANGLES,
                                     .index_size = 2,
                                     .has_user_indices = true,
                                     .index.user = words};
    const struct pipe_draw_start_count_bias biased[3] = {{0, 3, 5}, {3, 3, 5}, {6, 3, 6}};
    CHECK(join_run(c, &indexed, biased, 3, parts, &run) == 2 && run.part_count == 2 &&
          run.count == 6 && run.low == 0 && run.high == 2);
    indexed.index.user = (const uint8_t *)words + 1;
    CHECK(!join_run(c, &indexed, biased, 2, parts, &run) && !run.part_count);
    free(c->index_scratch);
    free(c);
}

/* A 16- or 32-bit index buffer that needs no conversion is read by the GPU where it lies, so
 * bytes written in place after the draw (never-written bytes, an unsynchronised map) are the
 * ones the frame's job fetches rows by: here the rewritten 0xffff, far past the six rows the draw
 * was checked for; the list marks the bytes it reads, so the resource layer renames or waits
 * for a later write of them (test_vertex_upload.c). A context made with robust buffer access
 * copies the indices before it reads their range and gives the GPU that copy, in the frame's
 * stream: a rewrite after the check, another thread's during the call too, changes nothing
 * the job reads. */
static void test_robust_indices(void)
{
    enum { ROWS = 6, INDICES = 6 };
    struct poulsback_context *c = calloc(1, sizeof(*c));
    struct state raster = {.kind = RASTER}, ve = {.kind = ELEMENTS};
    static float rows[ROWS][2];
    static uint8_t index_bytes[INDICES * 4];
    struct buffer vbo = {0}, ibo = {0};
    CHECK(c);
    c->bound[RASTER] = &raster;
    c->bound[ELEMENTS] = &ve;
    c->row_uploader = (struct u_upload_mgr *)&screen;
    ve.u.ve.count = 1;
    ve.u.ve.element[0] = (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32_FLOAT,
                                                      .src_stride = sizeof(rows[0])};
    ve.u.ve.components[0] = 4;
    ve.u.ve.bytes[0] = sizeof(rows[0]);
    vbo.storage = (struct poulsback_resource_gpu){next_handle++, next_va, sizeof(rows), rows};
    next_va += 0x10000u;
    add_alloc(vbo.storage.handle, vbo.storage.gpu_va, sizeof(rows), rows, false);
    ibo.storage =
        (struct poulsback_resource_gpu){next_handle++, next_va, sizeof(index_bytes), index_bytes};
    next_va += 0x10000u;
    add_alloc(ibo.storage.handle, ibo.storage.gpu_va, sizeof(index_bytes), index_bytes, false);
    c->vb_count = 1;
    c->vb[0] = (struct pipe_vertex_buffer){.buffer.resource = &vbo.base};
    for (unsigned size = 2; size <= 4; size += 2)
        for (unsigned robust = 0; robust < 2; ++robust) {
            const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES,
                                                .index_size = (uint8_t)size,
                                                .index.resource = &ibo.base,
                                                .instance_count = 1};
            /* from the buffer's second index on: the copy's start is its own */
            const struct pipe_draw_start_count_bias draw = {1, INDICES - 3, 0};
            struct poulsback_index_plan p;
            struct poulsback_vertex_plan inputs;
            struct poulsback_frame_gpu_draw g;
            memset(&g, 0, sizeof(g));
            for (uint32_t j = 0; j < INDICES; ++j) {
                const uint32_t v = (j * 5u + 2u) % ROWS;
                memcpy(index_bytes + j * size, &v, size);
            }
            c->robust_access = robust;
            c->buffers_in_parts = &in_parts;
            stream_left = POULSBACK_FRAME_VERTEX_BYTES;
            read_offset = read_bytes = 0;
            CHECK(!poulsback_vertex_indices_prepare(c, &info, &draw, &p));
            CHECK(p.direct == !robust && !p.sequence && p.high < ROWS && p.count == draw.count);
            CHECK(robust ? p.indices == p.snapshot && (const uint8_t *)p.indices != index_bytes &&
                               !p.start
                         : !p.snapshot && p.start == draw.start);
            /* between the range check and the emit: a robust draw no longer reads the buffer */
            if (robust)
                memset(index_bytes, 0xff, sizeof(index_bytes));
            CHECK(!poulsback_vertex_elements_prepare(c, 0, p.low, p.high, 0, NULL, 0, 0, 0, NULL,
                                                     &inputs));
            if (p.direct) { /* gpu_operation's address of a direct list */
                g.index_handle = ibo.storage.handle;
                g.index_address = ibo.storage.gpu_va;
            }
            CHECK(!poulsback_vertex_indices_emit(c, &p, 1, &g));
            CHECK(!poulsback_vertex_elements_emit(c, &inputs, 1, &g));
            CHECK((g.index_handle == ibo.storage.handle) == !robust && g.count == draw.count &&
                  g.index32 == (size == 4));
            CHECK(robust ? !read_bytes
                         : read_offset == draw.start * size && read_bytes == draw.count * size);
            memset(index_bytes, 0xff, sizeof(index_bytes));
            const uint8_t *ix =
                gpu_read(g.index_handle, g.index_address, (size_t)g.count * size, "indices");
            CHECK(ix);
            for (uint32_t j = 0; j < draw.count; ++j) {
                uint32_t v = 0;
                memcpy(&v, ix + (size_t)j * size, size);
                CHECK(robust ? v == ((j + draw.start) * 5u + 2u) % ROWS : v >= ROWS);
            }
            poulsback_vertex_elements_release(&inputs);
            poulsback_vertex_indices_release(&p);
            free_streams();
        }
    remove_alloc(vbo.storage.handle);
    remove_alloc(ibo.storage.handle);
    free(c);
}

/* gpu_draw's path for one draw of C: its plan, then each slice's elements and lists, in order,
 * until the first refusal. Every row the GPU fetches for an emitted index is read as it would
 * be (gpu_read fails a read past its BO); *DRAWN counts the slices emitted. */
static int bounded_draw(struct poulsback_context *c, const struct pipe_draw_info *info,
                        const struct pipe_draw_start_count_bias *draw, unsigned *drawn)
{
    struct poulsback_index_plan p = {0}; /* as gpu_draw's */
    int e = poulsback_vertex_indices_prepare(c, info, draw, &p);
    *drawn = 0;
    c->buffers_in_parts = &in_parts;
    for (uint32_t offset = 0; !e;) {
        struct poulsback_index_plan slice;
        struct poulsback_vertex_plan inputs;
        struct poulsback_frame_gpu_draw g;
        e = poulsback_vertex_indices_slice(&p, offset, &slice);
        if (e)
            break;
        CHECK(!slice.direct); /* a robust draw never gives the GPU the index buffer */
        stream_left = POULSBACK_FRAME_VERTEX_BYTES;
        memset(&g, 0, sizeof(g));
        e = poulsback_vertex_elements_prepare(
            c, info->index_size ? draw->index_bias : 0, slice.low, slice.high, slice.first_vertex,
            slice.gather, slice.span, slice.provoking, mesa_vertices_per_prim(slice.list),
            slice.flat, &inputs);
        if (e)
            break;
        poulsback_vertex_indices_list(&slice, &g);
        g.element_count = inputs.element_count;
        memcpy(g.element, inputs.element, g.element_count * sizeof(*g.element));
        e = poulsback_vertex_indices_emit(c, &slice, 1, &g);
        if (!e)
            e = poulsback_vertex_elements_emit(c, &inputs, 1, &g);
        const unsigned size = g.index32 ? 4u : 2u;
        const uint8_t *ix =
            e ? NULL : gpu_read(g.index_handle, g.index_address, (size_t)g.count * size, "indices");
        CHECK(e || ix);
        for (uint32_t j = 0; ix && j < g.count; ++j) {
            uint32_t v = 0;
            memcpy(&v, ix + (size_t)j * size, size);
            for (uint32_t k = 0; k < g.element_count; ++k) {
                const struct poulsback_frame_gpu_element *el = &g.element[k];
                CHECK(gpu_read(el->handle, el->address + (uint64_t)v * el->stride, el->dwords * 4u,
                               "vertex"));
            }
        }
        poulsback_vertex_elements_release(&inputs);
        if (e)
            break;
        ++*drawn;
        offset += slice.count;
    }
    poulsback_vertex_indices_release(&p);
    free_streams();
    return e == 1 ? 0 : e;
}

/* The promise of the screen's robust_buffer_access_behavior for vertex input: a robust
 * context's draw that would fetch outside its vertex or index buffer is refused before any list
 * is emitted (-EOPNOTSUPP: the context skips it by name and goes on), and every row an accepted
 * draw makes the GPU fetch lies inside the vertex buffer. Out of range: an index one past the
 * rows, the largest index of its size (a list the gather path takes for 32 bits), a base vertex
 * that moves the rows past either end, an index range past the index buffer and arrays past
 * the vertex buffer's end, for 8-, 16- and 32-bit indices. */
static void test_robust_out_of_range(void)
{
    enum { ROWS = 6, INDICES = 8 };
    struct poulsback_context *c = calloc(1, sizeof(*c));
    struct state raster = {.kind = RASTER}, ve = {.kind = ELEMENTS};
    static float rows[ROWS][2];
    static uint8_t index_bytes[INDICES * 4];
    struct buffer vbo = {0}, ibo = {0};
    const unsigned overruns = stream_overruns;
    unsigned drawn;
    CHECK(c);
    c->robust_access = true;
    c->bound[RASTER] = &raster;
    c->bound[ELEMENTS] = &ve;
    c->row_uploader = (struct u_upload_mgr *)&screen;
    ve.u.ve.count = 1;
    ve.u.ve.element[0] = (struct pipe_vertex_element){.src_format = PIPE_FORMAT_R32G32_FLOAT,
                                                      .src_stride = sizeof(rows[0])};
    ve.u.ve.components[0] = 4;
    ve.u.ve.bytes[0] = sizeof(rows[0]);
    vbo.storage = (struct poulsback_resource_gpu){next_handle++, next_va, sizeof(rows), rows};
    next_va += 0x10000u;
    add_alloc(vbo.storage.handle, vbo.storage.gpu_va, sizeof(rows), rows, false);
    c->vb_count = 1;
    c->vb[0] = (struct pipe_vertex_buffer){.buffer.resource = &vbo.base};
    for (unsigned size = 1; size <= 4; size *= 2) {
        const uint32_t largest = size == 4 ? UINT32_MAX : (1u << (8u * size)) - 1u;
        static const struct {
            unsigned start, count, at; /* AT: the index made BAD, INDICES for none */
            int32_t bias;
            uint32_t bad;
            bool refused;
        } cases[] = {{0, 6, INDICES, 0, 0, false}, {2, 6, INDICES, 0, 0, false},
                     {0, 6, 4, 0, ROWS, true},     {0, 6, 1, 0, UINT32_MAX, true},
                     {0, 6, INDICES, 1, 0, true},  {0, 6, INDICES, -1, 0, true},
                     {3, 6, INDICES, 0, 0, true},  {INDICES, 3, INDICES, 0, 0, true}};
        ibo.storage = (struct poulsback_resource_gpu){next_handle++, next_va,
                                                      (size_t)INDICES * size, index_bytes};
        next_va += 0x10000u;
        add_alloc(ibo.storage.handle, ibo.storage.gpu_va, ibo.storage.bytes, index_bytes, false);
        const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES,
                                            .index_size = (uint8_t)size,
                                            .index.resource = &ibo.base,
                                            .instance_count = 1};
        for (unsigned k = 0; k < ARRAY_SIZE(cases); ++k) {
            /* rows 0..5, each index of the draw's two triangles a different one */
            for (uint32_t j = 0; j < INDICES; ++j) {
                uint32_t v = j < cases[k].start ? ROWS - 1u : (j - cases[k].start) % ROWS;
                if (j == cases[k].at)
                    v = cases[k].bad == UINT32_MAX ? largest : cases[k].bad;
                memcpy(index_bytes + j * size, &v, size);
            }
            const struct pipe_draw_start_count_bias draw = {cases[k].start, cases[k].count,
                                                            cases[k].bias};
            snprintf(case_text, sizeof(case_text), "robust %u-bit case %u", 8u * size, k);
            const int e = bounded_draw(c, &info, &draw, &drawn);
            CHECK(cases[k].refused ? e == -EOPNOTSUPP && !drawn : !e && drawn == 1);
        }
        remove_alloc(ibo.storage.handle);
    }
    /* arrays: rows 0..5 drawn, rows from 1 and from 6 on, and a start far past the end, refused */
    const struct pipe_draw_info arrays = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1};
    static const struct pipe_draw_start_count_bias in = {0, 6, 0}, past[] = {{1, 6, 0},
                                                                             {ROWS, 3, 0},
                                                                             {0x7ffffff0u, 3, 0}};
    CHECK(!bounded_draw(c, &arrays, &in, &drawn) && drawn == 1);
    for (unsigned k = 0; k < ARRAY_SIZE(past); ++k)
        CHECK(bounded_draw(c, &arrays, &past[k], &drawn) == -EOPNOTSUPP && !drawn);
    CHECK(stream_overruns == overruns);
    remove_alloc(vbo.storage.handle);
    free(c);
}

/* The facts poulsback_vertex.c keeps per IR (facts_of) and the bias mask's zero shortcut equal
 * the scans a draw made before: seeded random constant arrays of every kind, and biases from
 * zero to dense. */
static uint32_t facts_seed = 0x2545f491u;
static uint32_t facts_random(void)
{
    facts_seed ^= facts_seed << 13;
    facts_seed ^= facts_seed >> 17;
    facts_seed ^= facts_seed << 5;
    return facts_seed;
}
static void test_shader_facts(void)
{
    static struct sgx535_vertex_nir_program ir;
    for (unsigned round = 0; round < 2000; round++) {
        uint32_t samplers = 0, loop_cap = 0;
        struct poulsback_local_area local = {0};
        bool fits = true;
        memset(&ir, 0, sizeof(ir));
        ir.constant_count = facts_random() % SGX535_VERTEX_CONSTANTS;
        for (uint32_t k = 0; k < ir.constant_count; k++) {
            uint32_t kind = facts_random() % (SGX535_VERTEX_TC_BIAS + 1u), value;
            if (kind == SGX535_VERTEX_TEXTURE)
                value = (facts_random() % SGX535_VERTEX_SAMPLERS) << 2 | facts_random() % 3u;
            else if (kind == SGX535_VERTEX_LOCAL)
                value = 4u * (facts_random() % 80u); /* zero and too wide strides too */
            else
                value = facts_random() % 4096u;
            ir.constant[k] = (struct sgx535_vertex_constant){kind, value};
        }
        /* the scans as the draw made them */
        for (uint32_t k = 0; k < ir.constant_count; k++)
            if (ir.constant[k].kind == SGX535_VERTEX_TEXTURE)
                samplers |= 1u << (ir.constant[k].value >> 2);
        for (uint32_t k = 0; k < ir.constant_count; k++)
            if (ir.constant[k].kind == SGX535_VERTEX_LOOP_CAP)
                loop_cap = ir.constant[k].value;
        for (uint32_t k = 0; k < ir.constant_count; k++)
            if (ir.constant[k].kind == SGX535_VERTEX_LOCAL &&
                !poulsback_local_area_add(&local, ir.core, k, ir.constant[k].value)) {
                fits = false;
                break;
            }
        const struct facts f = facts_of(&ir);
        CHECK(f.samplers == samplers && f.loop_cap == loop_cap && f.local_fits == fits);
        CHECK(f.local.slot == local.slot && f.local.stride == local.stride &&
              f.local.bytes == local.bytes);
    }
    for (unsigned round = 0; round < 2000; round++) {
        struct poulsback_vertex_bias bias = {0};
        uint64_t mask = 0;
        const unsigned set = round % 4u ? facts_random() % 5u : 0u;
        for (unsigned n = 0; n < set; n++) {
            const uint32_t t = facts_random() % SGX535_VERTEX_TCS, c = facts_random() % 4u;
            bias.word[t][c] = facts_random() | 1u;
        }
        for (uint32_t t = 0; t < SGX535_VERTEX_TCS; t++)
            for (uint32_t c = 0; c < 4u; c++)
                mask |= (uint64_t)(bias.word[t][c] != 0) << (4u * t + c);
        CHECK(bias_mask(&bias) == mask);
    }
    /* the facts a draw reads are those of the program it was given last */
    struct poulsback_vertex_shader *vs = calloc(1, sizeof(*vs));
    struct sgx535_vertex_nir_program *scratch = calloc(1, sizeof(*scratch));
    CHECK(vs && scratch);
    vs->ir.constant_count = 1;
    vs->ir.constant[0] = (struct sgx535_vertex_constant){SGX535_VERTEX_LOOP_CAP, 7};
    scratch->constant_count = 1;
    scratch->constant[0] = (struct sgx535_vertex_constant){SGX535_VERTEX_LOOP_CAP, 9};
    vs->scratch = scratch;
    vs->ir_facts = facts_of(&vs->ir);
    vs->scratch_facts = facts_of(scratch);
    vs->variant[1].biased_facts = (struct facts){.loop_cap = 11};
    CHECK(program_facts(vs) == &vs->ir_facts && poulsback_vertex_shader_loop_instructions(vs) == 7);
    vs->use_scratch = true;
    CHECK(program_facts(vs) == &vs->scratch_facts &&
          poulsback_vertex_shader_loop_instructions(vs) == 9);
    vs->biased = &vs->ir; /* any IR: the variant's copy */
    vs->biased_facts = &vs->variant[1].biased_facts;
    CHECK(poulsback_vertex_shader_loop_instructions(vs) == 11);
    vs->biased = NULL;
    vs->use_scratch = false;
    /* The cap of an unknown bound is that of a fragment program's loops. A known bound runs whole
     * while SGX535_LOOP_JOBS jobs hold it, its last top the one that ends it; past them it
     * gets the rounds that they hold. */
    const uint32_t vertices = 40000, cap = 0x43df8000u; /* 447.0 */
    uint32_t word[SGX535_VERTEX_CONSTANTS], slot;
    vs->ir.constant[0].value = vs->ir_facts.loop_cap = 20;
    CHECK(poulsback_vertex_shader_constants(
              vs, NULL, 0, poulsback_vertex_shader_loops(vs, NULL, 0, vertices, 0, false).cap, word,
              &slot) == 1 &&
          word[0] == cap);
    const uint32_t whole = (uint32_t)((uint64_t)SGX535_LOOP_JOBS * SGX535_LOOP_JOB /
                                      (sgx535_loop_vertex_price(20) * vertices));
    CHECK(whole > 447u);
    for (unsigned over = 0; over < 2; over++) {
        vs->ir.trips = (struct sgx535_loop_trips){.count = 1,
                                                  .known = true,
                                                  .loop[0] = {.top = 1,
                                                              .compare = SGX535_LOOP_GE,
                                                              .step = 1.0f,
                                                              .limit = (float)(whole - 1u + over)}};
        const struct sgx535_loop_draw l =
            poulsback_vertex_shader_loops(vs, NULL, 0, vertices, 0, false);
        CHECK(l.cut == (bool)over && l.cap == whole - over && l.passes == whole);
        /* fewer than 16 vertices are charged as 16 */
        CHECK(sgx535_loop_charge(&l, 1u) == 16u * l.passes * l.price);
    }
    poulsback_vertex_shader_destroy(vs);
}

int main(void)
{
    test_shader_facts();
    test_edge_sources();
    test_edge_index_pipeline();
    test_quad_edge_masks();
    test_quad_edge_pipeline();
    test_polygon_default_masks();
    test_polygon_edge_pipeline();
    test_edge_viewports();
    test_ordered_face_pairs();
    static const enum mesa_prim small_modes[] = {MESA_PRIM_POINTS,       MESA_PRIM_LINES,
                                                 MESA_PRIM_LINE_LOOP,    MESA_PRIM_LINE_STRIP,
                                                 MESA_PRIM_TRIANGLES,    MESA_PRIM_TRIANGLE_STRIP,
                                                 MESA_PRIM_TRIANGLE_FAN, MESA_PRIM_QUADS,
                                                 MESA_PRIM_QUAD_STRIP,   MESA_PRIM_POLYGON};
    static const enum mesa_prim big_modes[] = {MESA_PRIM_TRIANGLES,    MESA_PRIM_TRIANGLE_STRIP,
                                               MESA_PRIM_TRIANGLE_FAN, MESA_PRIM_QUADS,
                                               MESA_PRIM_QUAD_STRIP,   MESA_PRIM_POLYGON};
    static const unsigned big_counts[] = {4502, 65537};
    static const unsigned starts[] = {0, 1, 7, 65533};
    /* sources of the big draws: arrays, 16-bit BO, 32-bit user (wide), 32-bit BO */
    static const unsigned big_sources[] = {0, 4, 8, 7};
    screen.resource_destroy = screen_destroy;
    add_alloc(91, 0x08000000u, sizeof(sequence_words), sequence_words, false);
    for (unsigned i = 0; i < POULSBACK_FRAME_SEQUENCE; i++)
        sequence_words[i] = (uint16_t)i;
    signal(SIGSEGV, protected_page);
    signal(SIGBUS, protected_page);
    test_merged_lists(small_modes, ARRAY_SIZE(small_modes));
    test_flat_skip();
    test_robust_indices();
    test_robust_out_of_range();
    unsigned layout = 0;
    for (unsigned m = 0; m < ARRAY_SIZE(small_modes); m++)
        for (unsigned count = 1; count <= 9; count++)
            for (unsigned si = 0; si < ARRAY_SIZE(starts); si++)
                for (unsigned s = 0; s < ARRAY_SIZE(sources); s++)
                    for (unsigned pv = 0; pv < 2; pv++)
                        for (unsigned splits = 0; splits < 3; splits += 2) {
                            struct draw_case d = {.mode = small_modes[m],
                                                  .start = starts[si],
                                                  .count = count,
                                                  .index_size = sources[s].size,
                                                  .user_indices = sources[s].user,
                                                  .misaligned = sources[s].misaligned,
                                                  .wide = sources[s].wide,
                                                  .bias = starts[si] == 7 ? 5 : 0,
                                                  .splits = splits,
                                                  .flatshade_first = pv,
                                                  .layout = layout++ % LAYOUTS};
                            /* two user buffers do not hold a 16-bit span of rows */
                            if (d.wide && d.layout == USER_TWO_BUFFERS)
                                d.layout = BO_FLOAT4_COLOR;
                            run(&d);
                        }
    /* Flat draws (GL 2.1 Table 2.12): each corner's element 1 is its primitive's provoking
     * vertex's, element 0 its own, for every primitive type, both conventions and every index
     * source whose rows two user buffers hold, split or not. */
    for (unsigned m = 0; m < ARRAY_SIZE(small_modes); m++)
        for (unsigned count = 1; count <= 9; count++)
            for (unsigned si = 0; si < ARRAY_SIZE(starts); si++)
                for (unsigned s = 0; s < ARRAY_SIZE(sources); s++)
                    for (unsigned variant = 0; variant < 4 && !sources[s].wide; variant++) {
                        struct draw_case d = {.mode = small_modes[m],
                                              .start = starts[si],
                                              .count = count,
                                              .index_size = sources[s].size,
                                              .user_indices = sources[s].user,
                                              .misaligned = sources[s].misaligned,
                                              .bias = starts[si] == 7 ? 5 : 0,
                                              .splits = 2u * (variant & 1u),
                                              .flatshade_first = variant >> 1,
                                              .layout = USER_TWO_BUFFERS,
                                              .flat = true};
                        run(&d);
                    }
    for (unsigned m = 0; m < ARRAY_SIZE(big_modes); m++)
        for (unsigned ci = 0; ci < ARRAY_SIZE(big_counts); ci++)
            for (unsigned si = 0; si < ARRAY_SIZE(starts); si++)
                for (unsigned s = 0; s < ARRAY_SIZE(big_sources); s++)
                    for (unsigned pv = 0; pv < 2; pv++) {
                        const struct source *x = &sources[big_sources[s]];
                        struct draw_case d = {.mode = big_modes[m],
                                              .start = starts[si],
                                              .count = big_counts[ci],
                                              .index_size = x->size,
                                              .user_indices = x->user,
                                              .wide = x->wide,
                                              .bias = starts[si] == 7 ? 5 : 0,
                                              .flatshade_first = pv,
                                              .layout = (s & 1u) ? USER_FLOAT3 : BO_FLOAT2};
                        run(&d);
                    }
    /* Client arrays whose row span fits 16 bits but not the frame's vertex bytes (60000 rows of
     * 20 bytes in two buffers): a loop's closing line, a fan's or polygon's hub and far rim, and
     * scattered indices stay that wide down to one primitive, and are drawn whole by gathering
     * their own rows (piglit long-line-loop, drawarrays-vertex-count 100000 varray). */
    static const enum mesa_prim wide_modes[] = {MESA_PRIM_LINE_LOOP, MESA_PRIM_TRIANGLE_FAN,
                                                MESA_PRIM_POLYGON, MESA_PRIM_TRIANGLES};
    for (unsigned m = 0; m < ARRAY_SIZE(wide_modes); m++)
        for (unsigned s = 0; s < 2; s++) {
            struct draw_case d = {.mode = wide_modes[m],
                                  .count = 60000,
                                  .index_size = s ? 2u : 0u,
                                  .user_indices = s,
                                  .layout = USER_TWO_BUFFERS,
                                  .drawn = true};
            run(&d);
            d.flat = true; /* gathered in slices of whole primitives */
            run(&d);
        }
    /* a stream that is nearly full: the draw fails or splits, nothing is appended */
    for (unsigned cap = 0; cap < 30000; cap += 1993)
        for (unsigned m = 0; m < 5; m++) {
            struct draw_case d = {.mode = m == 4   ? MESA_PRIM_QUADS
                                          : m & 1u ? MESA_PRIM_TRIANGLE_STRIP
                                                   : MESA_PRIM_TRIANGLE_FAN,
                                  .start = m & 1u,
                                  .count = 4502,
                                  .layout = USER_FLOAT3,
                                  .stream_cap = cap + 1,
                                  .edges = m >= 2};
            run(&d);
        }
    /* Polygon mode LINE: triangles, strips, fans, quads and quad strips as EDGETRIS lists from every
     * index source, flat or not, split or not, of rows more than 16 bits apart too (those smooth
     * only); the vertices and the provoking one are the fill draw's, every flag 0x0700, a quad's
     * pair 0x0500 and 0x0300 (its diagonal hidden). */
    static const enum mesa_prim edge_modes[] = {MESA_PRIM_TRIANGLES, MESA_PRIM_TRIANGLE_STRIP,
                                                MESA_PRIM_TRIANGLE_FAN, MESA_PRIM_QUADS,
                                                MESA_PRIM_QUAD_STRIP};
    for (unsigned m = 0; m < ARRAY_SIZE(edge_modes); m++) {
        for (unsigned count = 3; count <= 9; count += 3)
            for (unsigned si = 0; si < ARRAY_SIZE(starts); si++)
                for (unsigned s = 0; s < ARRAY_SIZE(sources); s++)
                    for (unsigned splits = 0; splits < 3; splits += 2) {
                        struct draw_case d = {.mode = edge_modes[m],
                                              .start = starts[si],
                                              .count = count + si,
                                              .index_size = sources[s].size,
                                              .user_indices = sources[s].user,
                                              .misaligned = sources[s].misaligned,
                                              .wide = sources[s].wide,
                                              .bias = starts[si] == 7 ? 5 : 0,
                                              .splits = splits,
                                              .flatshade_first = s & 1u,
                                              .layout = layout++ % LAYOUTS,
                                              .edges = true};
                        if (d.wide && d.layout == USER_TWO_BUFFERS)
                            d.layout = BO_FLOAT4_COLOR;
                        run(&d);
                        d.layout = USER_TWO_BUFFERS;
                        d.flat = true;
                        if (!d.wide)
                            run(&d);
                    }
        for (unsigned ci = 0; ci < ARRAY_SIZE(big_counts); ci++)
            for (unsigned s = 0; s < ARRAY_SIZE(big_sources); s++) {
                const struct source *x = &sources[big_sources[s]];
                /* an array fan's hub and its last vertices lie 65536 apart */
                struct draw_case d = {.mode = edge_modes[m],
                                      .start = starts[ci + 1u],
                                      .count = big_counts[ci],
                                      .index_size = x->size,
                                      .user_indices = x->user,
                                      .wide = x->wide,
                                      .layout = (s & 1u) ? USER_FLOAT3 : BO_FLOAT2,
                                      .edges = true};
                run(&d);
            }
    }
    CHECK(!compiled);
    printf("poulsback-vertex-primitives: %u cases, %u failing, %u capacity misses, %u checks\n",
           cases, case_failures, capacity_misses, checks);
    return case_failures ? 1 : 0;
}

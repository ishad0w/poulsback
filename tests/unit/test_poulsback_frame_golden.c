// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* What the GPU reads of the frame writer's jobs, against tests/unit/poulsback-frame.golden.
 *
 * Every frame is written to fake buffers, then read as the hardware reads it: from the register
 * tables to the TA stream, the state records, the PDS programs and what they transfer, the USE
 * programs they start, the background objects and a CPU draw's vertices. Its text names every
 * address and word on the way; bytes that nothing points at are not in it. A row of the golden file
 * is the digest of the frames of one case, and the first frame of some cases is there in full.
 *
 * Without an argument the text must equal the golden file. --print writes that file, --frames every
 * frame in full, for a comparison of two source trees. */
#include "poulsback_frame.h"
#include "test_frame_fakes.h"
#include <stdarg.h>

/* ---- the text ---- */

static char *text;
static size_t text_bytes, text_room;
static void say(const char *format, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *format, ...)
{
    va_list args;
    if (text_room - text_bytes < 512u) {
        text_room += 1u << 20;
        text = realloc(text, text_room);
        CHECK(text);
    }
    va_start(args, format);
    const int n = vsnprintf(text + text_bytes, text_room - text_bytes, format, args);
    va_end(args);
    CHECK(n >= 0 && n < 512);
    text_bytes += (size_t)n;
}

/* ---- the reader ---- */

static uint32_t at(const uint8_t *bytes, uint32_t word)
{
    uint32_t value;
    memcpy(&value, bytes + 4u * word, 4);
    return value;
}
static struct {
    uint64_t va;
    char kind;
} seen[8192];
static uint32_t seen_count;
/* True the first time a frame reads VA as KIND. */
static bool first(char kind, uint64_t va)
{
    for (uint32_t i = 0; i < seen_count; i++)
        if (seen[i].va == va && seen[i].kind == kind)
            return false;
    CHECK(seen_count < sizeof(seen) / sizeof(seen[0]));
    seen[seen_count].va = va;
    seen[seen_count++].kind = kind;
    return true;
}
static void words(const char *name, uint64_t va, const uint8_t *bytes, uint32_t count)
{
    say("%s %08x:", name, (uint32_t)va);
    for (uint32_t i = 0; i < count; i++)
        say("%s%08x", i && !(i % 8u) ? "\n  " : " ", at(bytes, i));
    say("\n");
}
#define USE_END (1u << 18) /* of an instruction's high word */
/* The USE program a PDS task word starts: bits 3:0 the bank, 7:4 and 18:8 the entry. */
static void use_program(uint32_t link)
{
    const uint32_t entry = ((link >> 4 & 15u) * 2048u + (link >> 8 & 2047u)) * 16u;
    const uint64_t va = 0x40000000u + (((link & 15u) - 3u) / 2u) * 0x80000u + entry;
    uint32_t n = 0;
    if (!first('u', va))
        return;
    CHECK(fake_bytes(va, 8));
    while (n < 512u && fake_bytes(va, 8u * (n + 1u)) &&
           !(at(fake_bytes(va + 8u * n, 8), 1) & USE_END))
        n++;
    words("use", va, fake_bytes(va, 8u * (n + 1u)), 2u * (n + 1u));
}
#define PDS_HALT 0xaf000000u
/* The PDS program at VA, DATA words and then code to its HALTS-th halt. */
static const uint8_t *pds_program(uint64_t va, uint32_t data, uint32_t halts)
{
    uint32_t n = data;
    CHECK(fake_bytes(va, 4u * data + 4u));
    for (; halts; n++) {
        CHECK(n < SGX535_PIXEL_PDS_MAX_WORDS);
        halts -= at(fake_bytes(va, 4u * (n + 1u)), n) == PDS_HALT;
    }
    if (first('p', va))
        words("pds", va, fake_bytes(va, 4u * n), n);
    return fake_bytes(va, 4u * n);
}
/* The words a PDS transfer (its address and its control word) brings: lines of 7:4 by 3:0. */
static const uint8_t *transfer(const char *name, uint32_t address, uint32_t control)
{
    const uint32_t count = ((control & 15u) + 1u) * ((control >> 4 & 15u) + 1u);
    const uint8_t *bytes = fake_bytes(address, 4u * count);
    if (bytes && first('d', address))
        words(name, address, bytes, count);
    return bytes;
}
#define PDS_BASE 0x20000000u
/* What a program with DATA words sends, by its unconditional MOVS: DOUTD (3 in bits 2:0) transfers
 * as NAME, DOUTU (5) starts USE code. Bits 22:18 name the pair of data words, which lie in every
 * other row of eight. The first transfer's words, or NULL. */
static const uint8_t *outputs(const char *name, const uint8_t *p, uint32_t data)
{
    const uint8_t *brought = NULL;
    for (uint32_t n = data; at(p, n) != PDS_HALT; n++) {
        const uint32_t word = at(p, n), pair = 2u * (word >> 18 & 31u);
        const uint32_t from = pair / 8u * 16u + pair % 8u;
        if (word >> 24 != 7u)
            continue;
        if ((word & 7u) == 3u) {
            const uint8_t *bytes = transfer(name, at(p, from), at(p, from + 1u));
            brought = brought ? brought : bytes;
        } else if ((word & 7u) == 5u) {
            use_program(at(p, from));
        }
    }
    return brought;
}
/* A pixel task of a state record: bits 31:26 the program's data in groups of four words, 23:0 its
 * address; 0: none. */
static void pixel_program(uint32_t word)
{
    const uint32_t data = (word >> 26) * 4u;
    if (word)
        outputs("secondary", pds_program(PDS_BASE | (word & 0xffffffu) << 4, data, 1), data);
}
/* A TA STATE entry's program: a state task brings a record and emits it, a vertex SECONDARY task
 * brings constants. The record names the pixel programs in its seventh group. */
static void state_task(uint32_t word, uint32_t control)
{
    const uint32_t data = (control >> 26) * 4u;
    const uint8_t *p = pds_program(PDS_BASE | (word & 0xffffffu) << 4, data, 1);
    const bool state = control & 1u << 17;
    const uint8_t *record = outputs(state ? "record" : "constants", p, data);
    if (!state || !data)
        return;
    CHECK(record);
    const uint32_t header = at(record, 0);
    if (!(header & 1u << 6))
        return;
    const uint32_t before = (uint32_t)__builtin_popcount(header & 63u);
    pixel_program(at(record, 1u + before));
    pixel_program(at(record, 3u + before));
}
/* A list's vertex program: its last two words name it and its data. The vertices of a CPU
 * draw, which the COUNT 16-bit indices at ADDRESS name, are its one element's. */
static void vertex_program(uint32_t word, uint32_t size, uint32_t address, uint32_t count)
{
    const uint64_t va = PDS_BASE | (word & 0xffffffu) << 4;
    const uint32_t data_words = (size & 0xffu) * 4u;
    const uint8_t *p = pds_program(va, data_words, 1);
    const uint32_t stride = at(p, 8);
    const uint8_t *indices = fake_bytes(address, 2u * count);
    uint32_t used = 0;
    for (uint32_t n = data_words; at(p, n) != PDS_HALT; n++)
        if (at(p, n) >> 24 == 3u && (at(p, n) & 7u) == 5u) {
            const uint32_t pair = 2u * (at(p, n) >> 18 & 31u);
            use_program(at(p, pair / 8u * 16u + pair % 8u));
        }
    if (!indices)
        return;
    for (uint32_t i = 0; i < count; i++) {
        uint16_t index;
        memcpy(&index, indices + 2u * i, 2);
        used = index >= used ? index + 1u : used;
        say("%s%u", i ? " " : "indices ", index);
    }
    say("\n");
    const uint8_t *data = fake_bytes(at(p, 0), stride * used);
    if (data && first('v', at(p, 0)))
        words("vertices", at(p, 0), data, stride / 4u * used);
}
static void ta_stream(uint64_t va)
{
    for (;;) {
        const uint8_t *e = fake_bytes(va, 8);
        CHECK(e);
        const uint32_t w = at(e, 0);
        uint32_t n = 2;
        if (w >> 30 == 3u) {
            words("ta end", va, e, 1);
            return;
        }
        if (w >> 30 == 2u) {
            n = 2u + (w >> 22 & 1u) + (w >> 23 & 1u) + 2u * (w >> 24 & 1u);
            e = fake_bytes(va, 4u * n);
            CHECK(e && (w >> 24 & 1u));
            words("ta list", va, e, n);
            vertex_program(at(e, n - 2u), at(e, n - 1u), at(e, 1), w & 0x3fffffu);
        } else {
            words("ta state", va, e, n);
            state_task(w, at(e, 1));
        }
        va += 4u * n;
    }
}
static uint64_t listed(const struct poulsback_frame_job *job, uint32_t bo, uint32_t offset)
{
    CHECK(bo && bo <= job->bo_count);
    const struct fake *f = fake_handle(job->bos[bo - 1u].handle);
    return f ? f->va + offset : 0;
}
/* A background object: its SECONDARY and primary programs, their words in groups 0 and 2. */
static void background(uint64_t va)
{
    const uint8_t *object = fake_bytes(va, 68);
    CHECK(object);
    words("background", va, object, 17);
    pixel_program(at(object, 0));
    pixel_program(at(object, 2));
}
static void registers(const struct poulsback_frame_job *job, const char *name,
                      const struct poulsback_submit_reg *regs, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        say("%s %03x %08x", name, regs[i].offset, regs[i].value);
        if (regs[i].bo)
            say(" bo %u+%x", job->bos[regs[i].bo - 1u].handle, regs[i].bo_offset);
        say("\n");
    }
}
static void job_text(const char *name, const struct poulsback_frame_job *job)
{
    seen_count = 0;
    say("frame %s: %ux%u%s%s, continuation %08x\nbos", name, job->width, job->height,
        job->raster_only ? " raster-only" : "", job->ta_samples ? " ta-samples" : "",
        job->continuation);
    for (uint32_t i = 0; i < job->bo_count; i++)
        say(" %u%s", job->bos[i].handle, job->bos[i].flags ? "w" : "");
    say("\n");
    registers(job, "ta", job->ta, job->ta_count);
    registers(job, "raster", job->raster, job->raster_count);
    for (uint32_t i = 0; i < job->ta_count; i++)
        if (job->ta[i].offset == 0x238)
            ta_stream(listed(job, job->ta[i].bo, job->ta[i].bo_offset));
    for (uint32_t i = 0; i < job->raster_count; i++) {
        const struct poulsback_submit_reg *r = &job->raster[i];
        if (r->offset == 0xa5c) {
            const uint8_t *event = pds_program(listed(job, r->bo, r->bo_offset), 16, 2);
            use_program(at(event, 0));
            transfer("pbe", at(event, 2), at(event, 3));
            use_program(at(event, 4));
        } else if (r->offset == 0x4c4) {
            background(listed(job, r->bo, r->bo_offset));
        }
    }
    if (job->continuation)
        background(listed(job, job->continuation & 0xffffffu, 0));
}

/* ---- the frames ---- */

static struct poulsback_frame_writer *w;
static struct poulsback_frame_bo pds, vertices, load_code, load_object, cont_code, cont_object;
static struct poulsback_frame_job job;

static void writer_new(void)
{
    static const struct poulsback_frame_bo_ops ops = {NULL, fake_alloc, fake_free, fake_idle};
    poulsback_frame_writer_destroy(w);
    fake_reset();
    CHECK(!poulsback_frame_writer_create(&ops, SGX_USE_SGX535, &w));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES, &vertices));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &load_code));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &load_object));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &cont_code));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &cont_object));
}

enum { SOLID, SMOOTH, FLAT, KINDS };
static const char *const kind_name[KINDS] = {"solid", "smooth", "flat"};
/* A draw of the frame: a KIND's program, the state it varies, and who runs its vertices. A colour is
 * an output of a vertex program: only a SOLID draw's vertices can be the CPU's. */
struct item {
    uint32_t kind, cull;
    const uint32_t *colour;
    bool perspective, gpu, own_state;
};
struct extent {
    uint32_t width, height;
    bool no_depth;
    uint32_t clear;
};
static const uint32_t red[4] = {0x3f800000u, 0, 0, 0x3f800000u},
                      grey[4] = {0x3e800000u, 0x3f000000u, 0x3f400000u, 0x3f333333u};

static uint32_t float_word(float value)
{
    uint32_t word;
    memcpy(&word, &value, 4);
    return word;
}
static struct poulsback_frame_shape draw_shape(const struct extent *e, const struct item *d)
{
    struct poulsback_frame_shape s = shape(d->kind == SOLID    ? POULSBACK_FRAME_SOLID
                                           : d->kind == SMOOTH ? POULSBACK_FRAME_SMOOTH
                                                               : POULSBACK_FRAME_FLAT);
    s.width = e->width, s.height = e->height;
    s.cull = d->cull;
    if (d->kind == SOLID && d->colour)
        memcpy(s.colour, d->colour, sizeof(s.colour));
    s.no_depth = e->no_depth;
    s.clear_argb = e->clear;
    return s;
}
static const uint32_t own_isp[6] = {0x01d01234u, 0x00000567u, 0, 0, 0, 0};
static struct poulsback_frame_vertices vertices_of(const struct item *d)
{
    static uint32_t position[3][4];
    static const uint32_t clip[3][4] = {{0xbf800000u, 0xbf000000u, 0x3f000000u, 0x3f800000u},
                                        {0x3f800000u, 0xbf800000u, 0x3e800000u, 0x3f800000u},
                                        {0, 0x3f800000u, 0x3f000000u, 0x3f800000u}};
    memcpy(position, clip, sizeof(position));
    for (unsigned i = 0; d->perspective && i < 3; i++)
        position[i][3] = 0x40000000u;
    return (struct poulsback_frame_vertices){
        .count = 3, .clip = position[0], .isp_groups = d->own_state ? 3u : 0u, .isp = own_isp};
}
/* Data at addresses that no buffer here holds: the reader stops at their address. */
#define DATA_HANDLE 7u
#define DATA_VA 0x68000000u
static const uint32_t constants[8] = {0, 0x3f800000u, 0x40000000u, 0x3f000000u, 1, 2, 3, 4};
static struct poulsback_frame_gpu_draw gpu_draw(const struct item *d,
                                                struct poulsback_frame_gpu_program *p)
{
    const bool colour = d->kind != SOLID;
    *p = program(colour, colour ? 2 : 1);
    return (struct poulsback_frame_gpu_draw){
        .program = p,
        .element_count = colour ? 2u : 1u,
        .element = {{DATA_HANDLE, DATA_VA, 4, 32}, {DATA_HANDLE, DATA_VA + 16u, 4, 32}},
        .constants = constants,
        .constant_count = 8,
        .index_handle = DATA_HANDLE,
        .index_address = DATA_VA + 0x10000u,
        .count = 6,
        .color = colour,
        .flat = d->kind == FLAT};
}
static void draw_items(const struct extent *e, const struct item *items, uint32_t count)
{
    for (uint32_t i = 0; i < count; i++) {
        const struct poulsback_frame_shape s = draw_shape(e, &items[i]);
        if (items[i].gpu) {
            struct poulsback_frame_gpu_program p;
            const struct poulsback_frame_gpu_draw d = gpu_draw(&items[i], &p);
            CHECK(!prepared_draw_gpu(w, &s, &d));
        } else {
            const struct poulsback_frame_vertices v = vertices_of(&items[i]);
            CHECK(!prepared_draw(w, &s, &v));
        }
    }
}
/* The attachments of a frame of E: no buffer here holds them. */
static struct poulsback_frame_buffer target_of(const struct extent *e)
{
    const uint32_t stride = (e->width * 4u + 127u) & ~127u;
    return (struct poulsback_frame_buffer){
        .handle = 1, .stride = stride, .gpu_va = 0xc0100000u, .size = 1u << 24};
}
static struct poulsback_frame_buffer depth_of(void)
{
    return (struct poulsback_frame_buffer){.handle = 2, .gpu_va = 0x50100000u, .size = 1u << 25};
}
/* What the engine takes of an ended job beside its words: the bytes of the vertex stream, by which it
 * sizes the next slots, and the pitch of the depth planes, which is ZLSCTL's where the job has one. */
static void frame_end(const char *name, const struct poulsback_frame_buffer *target,
                      const struct poulsback_frame_buffer *depth)
{
    memset(&job, 0xa5, sizeof(job));
    CHECK(!poulsback_frame_end(w, target, depth, &job));
    CHECK(job.stream_bytes <= vertices.size && job.zs_pitch >= job.width && !(job.zs_pitch % 32u));
    for (uint32_t i = 0; i < job.raster_count; i++)
        if (job.raster[i].offset == 0x480 && !job.raster_only)
            CHECK(job.zs_pitch == 16u * ((job.raster[i].value >> 8 & 0xffu) + 1u));
    job_text(name, &job);
}
static void frame_begin(void)
{
    begin_slot(w, &pds, &vertices);
    memset(poulsback_frame_use(w), 0, sizeof(struct poulsback_frame_use));
}
static void simple_frame(const char *name, const struct extent *e, const struct item *items,
                         uint32_t count)
{
    const struct poulsback_frame_buffer target = target_of(e), depth = depth_of();
    frame_begin();
    draw_items(e, items, count);
    frame_end(name, &target, &depth);
}

/* ---- the cases ---- */

static bool print_frames, print_golden;
static FILE *golden;
/* The next line of the golden file must be LINE (with its newline), or LINE is printed. */
static void golden_line(const char *line, size_t bytes)
{
    static char expected[512];
    if (print_golden) {
        fwrite(line, 1, bytes, stdout);
        return;
    }
    if (!fgets(expected, sizeof(expected), golden))
        expected[0] = 0;
    if (strlen(expected) == bytes && !memcmp(expected, line, bytes))
        return;
    fprintf(stderr, "poulsback-frame.golden has: %s\nthe writer has: %.*s", expected, (int)bytes,
            line);
    exit(1);
}
/* Ends case NAME: its digest, and with FULL its text up to the second frame. */
static void row(const char *name, bool full)
{
    uint64_t hash = UINT64_C(0xcbf29ce484222325);
    char line[256];
    for (size_t i = 0; i < text_bytes; i++)
        hash = (hash ^ (uint8_t)text[i]) * UINT64_C(0x100000001b3);
    CHECK(text_bytes);
    if (print_frames) {
        printf("== %s\n", name);
        fwrite(text, 1, text_bytes, stdout);
    } else {
        const int n = snprintf(line, sizeof(line), "%016llx %s\n", (unsigned long long)hash, name);
        golden_line(line, (size_t)n);
        const char *stop = strstr(text + 1, "\nframe ");
        const size_t bytes = stop ? (size_t)(stop - text) + 1u : text_bytes;
        for (size_t from = 0, to; full && from < bytes; from = to) {
            for (to = from; text[to++] != '\n';)
                ;
            golden_line(text + from, to - from);
        }
    }
    text_bytes = 0;
    checks++;
}
static char name[160];
#define NAME(...) (snprintf(name, sizeof(name), __VA_ARGS__), name)

static const struct extent sizes[] = {{16, 16, false, 0},    {64, 64, false, 0},
                                      {300, 200, false, 0},  {1024, 600, false, 0},
                                      {1280, 800, false, 0}, {2048, 2048, false, 0}};
#define SIZES (sizeof(sizes) / sizeof(sizes[0]))

/* One draw of every kind, size, cull and clear colour. */
static void shape_cases(void)
{
    static const uint32_t clear[] = {0, 0xff102030u, 0x80ffffffu};
    for (uint32_t size = 0; size < SIZES; size++)
        for (uint32_t no_depth = 0; no_depth < 2; no_depth++)
            for (uint32_t kind = 0; kind < KINDS; kind++) {
                struct extent e = sizes[size];
                e.no_depth = no_depth;
                for (uint32_t perspective = 0; perspective < (kind == SOLID ? 2u : 1u);
                     perspective++) {
                    writer_new();
                    for (uint32_t cull = 0; cull < 3; cull++) {
                        const struct item d = {.kind = kind,
                                               .cull = cull,
                                               .perspective = perspective,
                                               .gpu = kind != SOLID};
                        e.clear = clear[cull];
                        simple_frame(NAME("cull %u%s", cull, perspective ? " perspective" : ""), &e,
                                     &d, 1);
                    }
                }
                row(NAME("%s %ux%u%s", kind_name[kind], e.width, e.height,
                         no_depth ? " no depth" : ""),
                    size == 1 && !no_depth);
            }
}
/* The first draw of a size decides where its state lies: every order of the kinds, CPU
 * and GPU draws. */
static void order_cases(void)
{
    static const struct item items[] = {{.kind = SOLID, .colour = red},
                                        {.kind = SOLID, .gpu = true},
                                        {.kind = SMOOTH, .gpu = true},
                                        {.kind = FLAT, .gpu = true}};
    const uint32_t n = sizeof(items) / sizeof(items[0]);
    for (uint32_t no_depth = 0; no_depth < 2; no_depth++)
        for (uint32_t a = 0; a < n; a++) {
            const struct extent e = {300, 200, no_depth, 0xff336699u};
            for (uint32_t b = 0; b < n; b++) {
                const struct item both[2] = {items[a], items[b]};
                writer_new();
                simple_frame("one", &e, &items[a], 1);
                simple_frame("other", &e, &items[b], 1);
                simple_frame("both", &e, both, 2);
                writer_new();
                simple_frame("both first", &e, both, 2);
                simple_frame("one after", &e, &items[a], 1);
            }
            row(NAME("order from %s%s%s", kind_name[items[a].kind], items[a].gpu ? " gpu" : "",
                     no_depth ? " no depth" : ""),
                false);
        }
}
/* Draws prepared in one reservation and appended after it. */
static void prepared_cases(void)
{
    static const struct item items[] = {{.kind = SOLID, .colour = red},
                                        {.kind = SMOOTH, .gpu = true},
                                        {.kind = SOLID, .own_state = true},
                                        {.kind = SOLID, .colour = grey, .gpu = true},
                                        {.kind = FLAT, .gpu = true, .cull = 2}};
    enum { ITEMS = sizeof(items) / sizeof(items[0]) };
    const struct extent e = {64, 64, false, 0xff102030u};
    const struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
    struct poulsback_frame_shape shapes[ITEMS];
    struct poulsback_frame_gpu_program programs[ITEMS];
    struct poulsback_frame_gpu_draw draws[ITEMS];
    struct poulsback_frame_prepare in[ITEMS];
    for (uint32_t i = 0; i < ITEMS; i++) {
        shapes[i] = draw_shape(&e, &items[i]);
        draws[i] = gpu_draw(&items[i], &programs[i]);
        in[i] = (struct poulsback_frame_prepare){.shape = &shapes[i],
                                                 .gpu = items[i].gpu ? &draws[i] : NULL,
                                                 .vertex_bytes = items[i].gpu ? 0u : 3u * 16u,
                                                 .isp_groups = items[i].own_state ? 3u : 0u};
    }
    const struct poulsback_frame_space space = {.items = in, .item_count = ITEMS, .objects = ITEMS};
    writer_new();
    for (uint32_t frames = 0; frames < 2; frames++) {
        frame_begin();
        CHECK(!poulsback_frame_prepare(w, &space, in, ITEMS));
        for (uint32_t i = 0; i < ITEMS; i++) {
            const struct poulsback_frame_vertices v = vertices_of(&items[i]);
            CHECK(!(items[i].gpu ? poulsback_frame_draw_gpu(w, &shapes[i], &draws[i])
                                 : poulsback_frame_draw(w, &shapes[i], &v)));
        }
        frame_end(NAME("%u", frames), &target, &depth);
    }
    row("prepared", false);
}
/* Draws that differ in uniforms and in state of their own, past one arena chunk and past the groups
 * a size keeps. */
static void group_cases(void)
{
    const struct extent e = {64, 64, false, 0xff102030u};
    const struct item d[] = {{.kind = SOLID, .colour = red},
                             {.kind = SOLID, .colour = grey, .cull = 1},
                             {.kind = SOLID, .colour = red, .own_state = true},
                             {.kind = FLAT, .gpu = true},
                             {.kind = SOLID, .gpu = true, .colour = grey},
                             {.kind = SOLID, .colour = red}};
    writer_new();
    simple_frame("mixed", &e, d, 6);
    row("uniforms and own state", true);
    writer_new();
    for (uint32_t frames = 0; frames < 5; frames++) {
        const struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
        frame_begin();
        for (uint32_t i = 0; i < 128; i++) {
            const uint32_t colour[4] = {float_word((float)(frames * 128u + i) / 1024.0f), 0, 0,
                                        0x3f800000u};
            const struct item one = {.kind = SOLID, .colour = colour, .cull = i % 3u};
            draw_items(&e, &one, 1);
        }
        frame_end(NAME("%u", frames), &target, &depth);
    }
    row("640 colours", false);
}
/* Every target form, stride and twiddled, with its continuation and as a loading frame. */
static void target_cases(void)
{
    static const uint32_t bytes[] = {4, 2, 2, 2, 1, 1, 2};
    static const char *const form[] = {"BGRA8", "565", "1555", "4444", "A8", "R8", "RG8"};
    const struct item draw = {.kind = SMOOTH, .gpu = true};
    for (uint32_t f = 0; f <= POULSBACK_FRAME_TARGET_R8G8; f++) {
        for (uint32_t size = 0; size < SIZES; size++)
            for (uint32_t wide = 0; wide < 2; wide++) {
                const struct extent e = sizes[size];
                struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
                target.format = (uint8_t)f;
                target.stride = (((e.width + 31u) & ~31u) + 32u * wide) * bytes[f];
                if (target.stride / bytes[f] > 2048u || (wide && !f))
                    continue;
                writer_new();
                for (uint32_t load = 0; load < (f ? 1u : 2u); load++) {
                    frame_begin();
                    if (load)
                        poulsback_frame_load(w, &load_code, &load_object);
                    poulsback_frame_continuation(w, &cont_code, &cont_object);
                    draw_items(&e, &draw, 1);
                    frame_end(NAME("%ux%u stride %u%s", e.width, e.height, target.stride,
                                   load ? " load" : ""),
                              &target, &depth);
                }
            }
        row(NAME("rows %s", form[f]), false);
    }
    /* A target that ends at its last pixel, without the row's padding, is not sampled. */
    writer_new();
    for (uint32_t size = 0; size < SIZES; size++) {
        const struct extent e = sizes[size];
        struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
        target.size = (uint64_t)target.stride * (e.height - 1u) + e.width * 4u;
        frame_begin();
        poulsback_frame_continuation(w, &cont_code, &cont_object);
        draw_items(&e, &draw, 1);
        frame_end(NAME("%ux%u", e.width, e.height), &target, &depth);
        CHECK(!job.continuation == (e.width % 32u != 0));
    }
    row("tight BGRA8", false);
    for (uint32_t f = 0; f < POULSBACK_FRAME_TARGET_A8; f++) {
        for (uint32_t side = 1; side <= 2048; side *= 2)
            for (uint32_t part = 0; part < 3; part++) {
                /* the whole level, its corner, and a level twice as wide */
                const struct extent e = {part == 1 ? side - side / 4u : side,
                                         part == 1 ? side - side / 8u : side, part == 2, 0};
                struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
                target.format = (uint8_t)f;
                target.twiddled = true;
                target.stride = 0;
                if (part)
                    target.level_width = side, target.level_height = side;
                if (part == 2)
                    target.level_width *= 2u;
                if ((part && side < 16) || target.level_width > 2048u)
                    continue;
                writer_new();
                frame_begin();
                poulsback_frame_continuation(w, &cont_code, &cont_object);
                draw_items(&e, &draw, 1);
                frame_end(NAME("side %u part %u", side, part), &target, &depth);
            }
        row(NAME("twiddled %s", form[f]), false);
    }
}
/* What a frame loads and stores: the depth buffer's own pitch, layout, discards and chains. */
static void depth_cases(void)
{
    const struct extent e = {300, 200, false, 0xff102030u};
    const struct item draws[] = {{.kind = SOLID}, {.kind = SOLID, .own_state = true}};
    for (uint32_t load = 0; load < 2; load++) {
        writer_new();
        for (uint32_t bits = 0; bits < 64; bits++) {
            struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
            depth.no_depth_load = bits & 1u;
            depth.no_depth_store = bits & 2u;
            depth.nostore_split = bits & 4u;
            depth.tiled = bits & 8u;
            depth.stride = bits & 16u ? 2048u : 0u;
            if (bits & 16u)
                target.stride = 1536;
            frame_begin();
            if (load)
                poulsback_frame_load(w, &load_code, &load_object);
            poulsback_frame_continuation(w, &cont_code, &cont_object);
            draw_items(&e, &draws[bits >> 5], 1);
            if (load && target.stride != 1280u) /* the sampled load is of the frame's own pitch */
                poulsback_frame_load(w, NULL, NULL);
            frame_end(NAME("bits %02x", bits), &target, &depth);
        }
        row(load ? "loaded depth" : "cleared depth", false);
    }
    for (uint32_t bits = 1; bits < 16; bits++) {
        const struct poulsback_frame_depth_chain chain = {.scratch_handle = 3,
                                                          .scratch_size = 1u << 24,
                                                          .pitch = 512,
                                                          .rows = 200,
                                                          .stencil = bits & 4u,
                                                          .load_scratch = bits & 1u,
                                                          .store_scratch = bits & 2u};
        struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
        if (!(bits & 3u))
            continue;
        depth.chain = &chain;
        depth.tiled = bits & 8u;
        writer_new();
        frame_begin();
        if (bits & 1u)
            poulsback_frame_load(w, &load_code, &load_object);
        poulsback_frame_continuation(w, &cont_code, &cont_object);
        draw_items(&e, draws, 1);
        frame_end(NAME("bits %x", bits), &target, &depth);
    }
    row("chains", false);
}
/* Regions with and without depth, from the origin and from later tiles. A region moves its CPU
 * draws' positions by float arithmetic: with those its far corner halves the frame, which is exact
 * in every float unit. */
static void region_cases(void)
{
    static const uint32_t box[][4] = {
        {0, 0, 64, 64},     {48, 0, 80, 256},     {112, 112, 16, 16},   {0, 256, 512, 256},
        {512, 0, 512, 512}, {1008, 496, 16, 16},  {512, 256, 512, 256}, /* exact */
        {16, 32, 100, 90},  {640, 400, 200, 100}, {0, 384, 1000, 120}};
    static const struct item draws[] = {{.kind = SOLID, .gpu = true},
                                        {.kind = SMOOTH, .gpu = true},
                                        {.kind = SOLID, .colour = red},
                                        {.kind = SOLID, .colour = grey, .cull = 1}};
    for (uint32_t no_depth = 0; no_depth < 2; no_depth++) {
        const struct extent e = {1024, 512, no_depth, 0xff102030u};
        for (uint32_t load = 0; load < 2; load++) {
            writer_new();
            for (uint32_t i = 0; i < sizeof(box) / sizeof(box[0]); i++) {
                struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
                target.region_x = box[i][0], target.region_y = box[i][1];
                target.region_width = box[i][2], target.region_height = box[i][3];
                frame_begin();
                if (load)
                    poulsback_frame_load(w, &load_code, &load_object);
                poulsback_frame_continuation(w, &cont_code, &cont_object);
                draw_items(&e, draws, i < 7 ? 4 : 2);
                frame_end(NAME("box %u%s", i, load ? " load" : ""), &target, &depth);
                CHECK(job.width == box[i][0] + box[i][2] && job.height == box[i][1] + box[i][3]);
            }
        }
        row(NAME("regions%s", no_depth ? " no depth" : ""), false);
    }
}
/* GPU draws with a fragment program of their own: every kind of list, their outputs, instances and
 * constants. */
static void list_cases(void)
{
    static const uint32_t pixel[2] = {0, USE_END};
    static const struct {
        uint32_t count, temps, elements;
        bool points, lines, edges, index32, flat, base;
        uint8_t clip_planes, tc_count, tc[4];
    } lists[] = {
        {.count = 6, .temps = 1, .elements = 1},
        {.count = 6, .temps = 24, .elements = 8, .index32 = true},
        {.count = 6, .temps = 48, .elements = 2, .flat = true, .tc_count = 1, .tc = {4}},
        {.count = 5, .temps = 12, .elements = 1, .points = true},
        {.count = 8, .temps = 13, .elements = 3, .lines = true, .tc_count = 2, .tc = {1, 2}},
        {.count = 8,
         .temps = 7,
         .elements = 4,
         .lines = true,
         .flat = true,
         .tc_count = 1,
         .tc = {4}},
        {.count = 12, .temps = 3, .elements = 5, .edges = true, .clip_planes = 3},
        {.count = 3,
         .temps = 16,
         .elements = 2,
         .base = true,
         .clip_planes = 8,
         .tc_count = 4,
         .tc = {4, 3, 2, 1}},
        {.count = 3, .temps = 2, .elements = 2, .base = true}};
    const struct extent e = {300, 200, false, 0xff102030u};
    const struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
    writer_new();
    frame_begin();
    for (uint32_t i = 0; i < sizeof(lists) / sizeof(lists[0]); i++) {
        const struct item item = {.kind = lists[i].flat   ? FLAT
                                          : lists[i].base ? SMOOTH
                                                          : SOLID,
                                  .gpu = true};
        const struct poulsback_frame_shape s = draw_shape(&e, &item);
        struct poulsback_frame_gpu_program p;
        struct poulsback_frame_gpu_draw d = gpu_draw(&item, &p);
        const struct poulsback_frame_fragment fragment = {.id = 100u + i,
                                                          .words = pixel,
                                                          .instruction_count = 1,
                                                          .temps = 1,
                                                          .constants = constants,
                                                          .constant_count = i & 1u ? 8u : 0u,
                                                          .isp_groups = i % 3u ? 3u : 0u,
                                                          .isp = {own_isp[0], own_isp[1]},
                                                          .has_viewport = i & 1u,
                                                          .viewport = {1, 2, 3, 4, 5, 6},
                                                          .base = lists[i].base};
        p.id = 200u + i, p.temps = lists[i].temps;
        d.fragment = &fragment;
        d.element_count = lists[i].elements;
        for (uint32_t k = 0; k < lists[i].elements; k++)
            d.element[k] = (struct poulsback_frame_gpu_element){DATA_HANDLE, DATA_VA + 16u * k,
                                                                1u + k % 4u, 128};
        d.count = lists[i].count, d.index32 = lists[i].index32;
        d.points = lists[i].points, d.lines = lists[i].lines, d.edges = lists[i].edges;
        d.clip_planes = lists[i].clip_planes, d.tc_count = lists[i].tc_count;
        memcpy(d.tc, lists[i].tc, sizeof(lists[i].tc));
        CHECK(!prepared_draw_gpu(w, &s, &d));
    }
    frame_end("lists", &target, &depth);
    row("lists", true);
}
/* The one sampled draw that ends raster-only, and one that a second draw keeps on the TA. */
static void sample_cases(void)
{
    static const struct poulsback_frame_sample sample = {
        .words = {{0x001e0000u, 0x6c0ff0ffu, 0x70100000u}}, .uv = {0.0f, 1.0f, 1.0f, 0.0f}};
    const struct item draw = {.kind = SMOOTH, .gpu = true};
    for (uint32_t more = 0; more < 2; more++) {
        for (uint32_t size = 0; size < SIZES; size++) {
            const struct extent e = {sizes[size].width, sizes[size].height, true, 0xff102030u};
            const struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
            const struct poulsback_frame_shape s = draw_shape(&e, &draw);
            struct poulsback_frame_gpu_program p;
            struct poulsback_frame_gpu_draw d = gpu_draw(&draw, &p);
            d.sample = &sample;
            writer_new();
            frame_begin();
            poulsback_frame_continuation(w, &cont_code, &cont_object);
            CHECK(!prepared_draw_gpu(w, &s, &d));
            draw_items(&e, &draw, more);
            frame_end(NAME("%ux%u", e.width, e.height), &target, &depth);
            CHECK(job.raster_only == !more);
        }
        row(more ? "sampled draw with another" : "raster-only", !more);
    }
}

/* The last job of a split chain: it loads the scratch, and may discard the attachment, whose
 * planes it then does not store. */
static void last_job_cases(void)
{
    const struct extent e = {300, 200, false, 0xff102030u};
    const struct item draws[] = {{.kind = SOLID}, {.kind = SMOOTH, .gpu = true}};
    for (uint32_t bits = 0; bits < 32; bits++) {
        const struct poulsback_frame_depth_chain chain = {.scratch_handle = 3,
                                                          .scratch_size = 1u << 24,
                                                          .pitch = 512,
                                                          .rows = 200,
                                                          .stencil = bits & 1u,
                                                          .load_scratch = true};
        struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
        depth.chain = &chain;
        depth.no_depth_store = bits & 2u;
        depth.nostore_split = bits & 4u;
        depth.tiled = bits & 8u;
        depth.stride = bits & 16u ? 2048u : 0u;
        writer_new();
        frame_begin();
        poulsback_frame_load(w, &load_code, &load_object);
        poulsback_frame_continuation(w, &cont_code, &cont_object);
        draw_items(&e, draws, 2);
        frame_end(NAME("bits %02x", bits), &target, &depth);
    }
    row("last job of a chain", false);
}
/* More buffers than every frame has places for: draws take the places the frame state's arenas
 * leave, up to the last, and no draw that needs a new kind joins them. A region frame of them stays
 * whole. */
static void pool_cases(void)
{
    const struct item first[] = {{.kind = SOLID, .gpu = true}, {.kind = SMOOTH, .gpu = true}},
                      late = {.kind = FLAT, .gpu = true};
    for (uint32_t region = 0; region < 2; region++) {
        const struct extent e = {1024, 512, region, 0xff102030u};
        struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
        uint32_t n = 0;
        if (region)
            target.region_width = target.region_height = 64;
        writer_new();
        frame_begin();
        poulsback_frame_continuation(w, &cont_code, &cont_object);
        draw_items(&e, first, 2);
        for (int full = 0; !full; n += !full) {
            const struct poulsback_frame_shape s = draw_shape(&e, &first[0]);
            struct poulsback_frame_gpu_program p;
            struct poulsback_frame_gpu_draw d = gpu_draw(&first[0], &p);
            d.element[0].handle = 100u + n;
            full = prepared_draw_gpu(w, &s, &d);
            CHECK(!full || full == POULSBACK_PREPARE_NO_FIT);
        }
        CHECK(n > POULSBACK_FRAME_EXTRA_BOS && poulsback_frame_use(w)->bo_pressure);
        const struct poulsback_frame_shape s = draw_shape(&e, &late);
        struct poulsback_frame_gpu_program p;
        const struct poulsback_frame_gpu_draw d = gpu_draw(&late, &p);
        CHECK(prepared_draw_gpu(w, &s, &d) == POULSBACK_PREPARE_NO_FIT);
        frame_end(NAME("%u buffers", n), &target, &depth);
        CHECK(job.width == e.width && job.height == e.height);
    }
    row("places for buffers", false);
}
/* A slot's vertex buffer that is smaller than an operation needs, replaced before the first draw:
 * an array of the caller's and a draw that reads it. */
static void stream_cases(void)
{
    static const uint32_t bytes[] = {1000, 300u << 10, 1u << 20, 3u << 20, (4u << 20) - 65536u};
    const struct extent e = {300, 200, false, 0xff102030u};
    const struct item item = {.kind = SOLID, .gpu = true};
    const struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
    const struct poulsback_frame_shape s = draw_shape(&e, &item);
    struct poulsback_frame_bo slot;
    writer_new();
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 256u << 10, &slot));
    for (uint32_t i = 0; i < sizeof(bytes) / sizeof(bytes[0]); i++) {
        struct poulsback_frame_gpu_program p;
        struct poulsback_frame_gpu_draw d = gpu_draw(&item, &p);
        const struct poulsback_frame_prepare in = {.shape = &s, .gpu = &d};
        const struct poulsback_frame_space space = {
            .items = &in, .item_count = 1, .objects = 1, .stream_bytes = bytes[i] + 15u};
        uint32_t need = 0, handle;
        uint64_t address;
        void *cpu;
        begin_slot(w, &pds, &slot);
        d.element[0].handle = 0; /* the slot's own, not known yet */
        int ret = poulsback_frame_prepare(w, &space, &in, 1);
        if (ret == POULSBACK_PREPARE_NO_FIT) {
            CHECK(!poulsback_frame_stream_miss(w, &space, &slot, &need));
            ret = poulsback_frame_prepare(w, &space, &in, 1);
        }
        CHECK(!ret && !poulsback_frame_stream(w, bytes[i], 16, &cpu, &address, &handle));
        memset(cpu, 0, bytes[i]);
        d.element[0].handle = handle, d.element[0].address = address;
        CHECK(!poulsback_frame_draw_gpu(w, &s, &d));
        frame_end(NAME("%u bytes, need %u, slot %u, used", bytes[i], need, (uint32_t)slot.size),
                  &target, &depth);
        say("stream %u\n", job.stream_bytes);
    }
    row("vertex buffers", false);
}
/* Fragment programs that sample: up to sixteen buffers, several images in one buffer, dependent
 * reads that name none, a second phase and pixels that branch by themselves. */
static void texture_cases(void)
{
    static const uint32_t pixel[8] = {0, 0, 0, 0, 0, 0, 0, USE_END};
    static const struct {
        uint32_t iterations, mask, buffers, phase2, per_instance;
        bool packed;
    } reads[] = {{1, 1, 1, 0, 0, false},    {8, 0xff, 8, 0, 0, false},
                 {8, 0xff, 1, 0, 0, true},  {11, 0x5ff, 16, 2, 0, false},
                 {4, 0xa, 16, 2, 1, true},  {12, 0x7ff, 11, 0, 1, true},
                 {12, 0x0, 16, 0, 0, false}};
    const struct extent e = {300, 200, false, 0xff102030u};
    const struct item item = {.kind = SOLID, .gpu = true};
    const struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
    const struct poulsback_frame_shape s = draw_shape(&e, &item);
    writer_new();
    frame_begin();
    for (uint32_t i = 0; i < sizeof(reads) / sizeof(reads[0]); i++) {
        struct poulsback_frame_gpu_program p;
        struct poulsback_frame_gpu_draw d = gpu_draw(&item, &p);
        struct poulsback_frame_fragment f = {.id = 100u + i,
                                             .words = pixel,
                                             .instruction_count = 4,
                                             .temps = 3u + i,
                                             .phase2 = reads[i].phase2,
                                             .primary = 4u * reads[i].iterations,
                                             .iteration_count = reads[i].iterations,
                                             .texture_mask = reads[i].mask,
                                             .texture_bo_count = reads[i].buffers,
                                             .per_instance = reads[i].per_instance};
        for (uint32_t k = 0; k < reads[i].iterations; k++) {
            f.iteration[k] = 0x00001000u | k;
            f.texture[k].word[0] = 0x001e0000u, f.texture[k].word[1] = 0x6c03f03fu;
            f.texture[k].word[2] =
                reads[i].packed ? 0x70100000u + 0x480u * k : 0x70100000u + 0x4000u * k;
        }
        for (uint32_t k = 0; k < reads[i].buffers; k++)
            f.texture_bo[k] = 30u + k;
        d.fragment = &f;
        CHECK(!prepared_draw_gpu(w, &s, &d));
        CHECK(!prepared_draw_gpu(w, &s, &d)); /* the same pixel state again */
        /* with a fourth texture word it is another state, which the core cannot read */
        if (reads[i].mask) {
            f.texture[__builtin_ctz(reads[i].mask)].word[3] = 1u;
            f.generation++;
            CHECK(prepared_draw_gpu(w, &s, &d) == -EOPNOTSUPP);
        }
    }
    frame_end("textures", &target, &depth);
    row("textures", false);
}
/* What the writer keeps of earlier draws: more pixel states than it has places for, each asked for
 * again, and two vertex layouts that take the same place in turns while their addresses move. */
static void kept_cases(void)
{
    static const uint32_t pixel[2] = {0, USE_END};
    enum { STATES = 100 };
    const struct extent e = {300, 200, false, 0xff102030u};
    const struct item item = {.kind = SOLID, .gpu = true};
    const struct poulsback_frame_buffer target = target_of(&e), depth = depth_of();
    const struct poulsback_frame_shape s = draw_shape(&e, &item);
    struct poulsback_frame_gpu_program p;
    struct poulsback_frame_gpu_draw d = gpu_draw(&item, &p);
    writer_new();
    frame_begin();
    for (uint32_t i = 0; i < 2u * STATES; i++) {
        const struct poulsback_frame_fragment f = {.id = 100,
                                                   .words = pixel,
                                                   .instruction_count = 1,
                                                   .temps = 1,
                                                   .constants = constants,
                                                   .constant_count = 1u + i % STATES % 3u,
                                                   .isp_groups = 3,
                                                   .isp = {own_isp[0], 0x100u + i % STATES}};
        d.fragment = &f;
        CHECK(!prepared_draw_gpu(w, &s, &d));
        CHECK(i % 7u || !prepared_draw_gpu(w, &s, &d));
    }
    frame_end("states", &target, &depth);
    row("pixel states again", false);
    writer_new();
    frame_begin();
    d.fragment = NULL;
    for (uint32_t i = 0; i < 12; i++) {
        d.element_count = i & 1u ? 5u : 1u;
        for (uint32_t k = 0; k < d.element_count; k++)
            d.element[k] = (struct poulsback_frame_gpu_element){
                DATA_HANDLE, DATA_VA + 0x400u * i + 16u * k, 4, i & 1u ? 20u : 16u};
        CHECK(!prepared_draw_gpu(w, &s, &d));
    }
    frame_end("layouts", &target, &depth);
    row("vertex layouts in turns", false);
}

int main(int argc, char **argv)
{
    print_frames = argc == 2 && !strcmp(argv[1], "--frames");
    print_golden = argc == 2 && !strcmp(argv[1], "--print");
    CHECK(argc == 1 || print_frames || print_golden);
    if (argc == 1) {
        golden = fopen(POULSBACK_FRAME_GOLDEN, "r");
        CHECK(golden);
    }
    shape_cases();
    order_cases();
    prepared_cases();
    group_cases();
    target_cases();
    depth_cases();
    region_cases();
    list_cases();
    sample_cases();
    last_job_cases();
    pool_cases();
    stream_cases();
    texture_cases();
    kept_cases();
    poulsback_frame_writer_destroy(w);
    fake_reset();
    free(text);
    if (golden) {
        CHECK(fgetc(golden) == EOF);
        fclose(golden);
        printf("poulsback-frame-golden: every frame reads as recorded\n");
    }
    return 0;
}

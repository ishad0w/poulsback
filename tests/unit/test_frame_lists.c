// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A job lists every buffer that it reads or writes: the kernel keeps only those until it has ended.
 * Each form of a frame is built again with one buffer after the other in another place. Where a word
 * of the listed buffers follows, it is an address in the moved one, which the job then must list,
 * too. Registers name their buffers by the place in the list, and each place is compared with the
 * buffer that belongs there. What the job writes is flagged, and nothing else. */
#include "poulsback_frame_private.h"
#include "test_frame_fakes.h"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define SIZE 256u
#define SPLIT_AT 64u /* what a region leaves out */

/* ---- buffers with two places ---- */

static uint32_t moved;     /* the handle of the one in its second place, 0: none */
static uint64_t places[6]; /* a class's first free address */

static int alloc(void *data, uint32_t bo_class, uint64_t bytes, struct poulsback_frame_bo *out)
{
    const int ret = fake_alloc(data, bo_class, bytes, out);
    struct fake *const f = &fakes[fake_count - 1u];
    free(f->stored); /* not held against the kernel's check of the code */
    f->stored = NULL;
    f->va = (places[bo_class] + 2u * f->size - 1u) & ~(2u * f->size - 1u);
    places[bo_class] = f->va + 2u * f->size;
    f->va += f->handle == moved ? f->size : 0u;
    out->gpu_va = f->va;
    out->code = NULL;
    return ret;
}

/* ---- the forms ---- */

struct scene {
    enum sgx_use_core use;
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds, vertices, code, object, own_code, own_object, next_code,
        next_object, target, depth, scratch, data, texture[2];
    struct poulsback_frame_buffer colour, zs;
    struct poulsback_frame_depth_chain chain; /* zs.chain, which the checks read after the build */
    struct poulsback_frame_job job;
};
static struct sgx_texture_words texture_words(const struct scene *s, uint64_t va)
{
    struct sgx_texture_words words;
    s->w->core->background_rows(va, SIZE, SIZE, &words);
    CHECK(words.word[2]);
    return words;
}
static struct poulsback_frame_shape frame(bool no_depth)
{
    struct poulsback_frame_shape r = shape(POULSBACK_FRAME_SOLID);
    r.width = r.height = SIZE;
    r.no_depth = no_depth;
    return r;
}
static void begin(struct scene *s)
{
    poulsback_frame_begin(s->w, &s->pds, &s->vertices, &s->code, &s->object);
}
static void draw(struct scene *s, bool no_depth)
{
    static const uint32_t corners[12] = {0, 0,           0, 0x3f800000u, 0, 0,
                                         0, 0x3f800000u, 0, 0,           0, 0x3f800000u};
    const struct poulsback_frame_vertices v = {.count = 3, .clip = corners};
    const struct poulsback_frame_shape r = frame(no_depth);
    CHECK(!prepared_draw(s->w, &r, &v));
}
static int end(struct scene *s)
{
    return poulsback_frame_end(s->w, &s->colour, &s->zs, &s->job);
}
/* A draw of a vertex program with constants; TEXTURES: both of its programs read one; SAMPLE: it is
 * the copy of a texture. */
static void gpu_draw(struct scene *s, bool textures, const struct poulsback_frame_sample *sample)
{
    static const uint32_t constants[4] = {1, 2, 3, 4}, words[2];
    struct poulsback_frame_gpu_program p = program(false, 7);
    const struct poulsback_frame_shape r = frame(true);
    struct poulsback_frame_fragment f = {.id = 8,
                                         .words = words,
                                         .instruction_count = 1,
                                         .primary = 2,
                                         .iteration_count = 1,
                                         .iteration = {0x06012201},
                                         .constants = constants,
                                         .constant_count = 4,
                                         .texture_mask = 1,
                                         .texture = {texture_words(s, s->texture[0].gpu_va)},
                                         .texture_bo_count = 1,
                                         .texture_bo = {s->texture[0].handle},
                                         .core = (uint8_t)s->use};
    uint32_t vertex_constants[4];
    const struct sgx_texture_words vertex_texture = texture_words(s, s->texture[1].gpu_va);
    p.core = (uint8_t)s->use;
    memcpy(vertex_constants, vertex_texture.word, sizeof(vertex_constants));
    const struct poulsback_frame_gpu_draw d = {.program = &p,
                                               .fragment = textures || sample ? &f : NULL,
                                               .element_count = 1,
                                               .element = {{s->data.handle, s->data.gpu_va, 4, 16}},
                                               .constants = textures ? vertex_constants : constants,
                                               .constant_count = 4,
                                               .index_handle = s->data.handle,
                                               .index_address = s->data.gpu_va + 2048u,
                                               .count = 3,
                                               .tc_count = textures || sample,
                                               .tc = {4},
                                               .texture_bo_count = textures,
                                               .texture_bo = {s->texture[1].handle},
                                               .sample = sample};
    CHECK(!prepared_draw_gpu(s->w, &r, &d));
}

static int plain(struct scene *s)
{
    begin(s);
    draw(s, true);
    return end(s);
}
static int with_depth(struct scene *s)
{
    begin(s);
    draw(s, false);
    return end(s);
}
static int stored_depth(struct scene *s)
{
    s->zs.no_depth_store = false;
    return with_depth(s);
}
static int loaded_depth(struct scene *s)
{
    begin(s);
    poulsback_frame_load(s->w, NULL, NULL);
    draw(s, false);
    return end(s);
}
static int gpu_draws(struct scene *s)
{
    begin(s);
    gpu_draw(s, false, NULL);
    gpu_draw(s, true, NULL);
    draw(s, true);
    return end(s);
}
static int old_picture(struct scene *s)
{
    begin(s);
    poulsback_frame_load(s->w, &s->own_code, &s->own_object);
    draw(s, true);
    return end(s);
}
static int continued(struct scene *s)
{
    begin(s);
    poulsback_frame_continuation(s->w, &s->own_code, &s->own_object);
    draw(s, true);
    const int ret = end(s);
    CHECK(ret || s->job.continuation);
    return ret;
}
/* What a frame over the old picture goes on with is the background that it began with. */
static int old_picture_continued(struct scene *s)
{
    begin(s);
    poulsback_frame_load(s->w, &s->own_code, &s->own_object);
    poulsback_frame_continuation(s->w, &s->next_code, &s->next_object);
    draw(s, true);
    const int ret = end(s);
    CHECK(ret || s->job.continuation);
    return ret;
}
/* The next one of the same size: the frame state is made already. */
static int second(struct scene *s)
{
    CHECK(!plain(s));
    return plain(s);
}
static int sampled_draw(struct scene *s)
{
    const struct poulsback_frame_sample sample = {texture_words(s, s->texture[0].gpu_va),
                                                  {0.0f, 1.0f, 0.0f, 1.0f}};
    begin(s);
    gpu_draw(s, false, &sample);
    const int ret = end(s);
    CHECK(ret || s->job.raster_only);
    return ret;
}
static int region(struct scene *s)
{
    s->colour.region_x = s->colour.region_y = SPLIT_AT;
    s->colour.region_width = s->colour.region_height = SPLIT_AT;
    const int ret = plain(s);
    CHECK(ret || s->job.width == (s->use == SGX_USE_SGX535 ? 2u * SPLIT_AT : SIZE));
    return ret;
}
static int twiddled(struct scene *s)
{
    s->colour.twiddled = true;
    return plain(s);
}
/* A job in the middle of a chain: it loads the depth of the one before from the scratch and stores
 * it there for the next. */
static int split(struct scene *s)
{
    s->chain = (struct poulsback_frame_depth_chain){
        s->scratch.handle, s->scratch.size, SIZE, SIZE, true, true, true};
    s->zs.chain = &s->chain;
    s->zs.no_depth_store = false;
    return loaded_depth(s);
}
/* The upper left quarter of FROM. */
static int copied(struct scene *s, const struct poulsback_frame_bo *from, uint32_t order)
{
    const struct poulsback_frame_copy c = {
        .sample = {texture_words(s, from->gpu_va), {0.0f, 0.5f, 0.0f, 0.5f}},
        .source = from->handle,
        .width = SIZE / 2u,
        .height = SIZE / 2u,
        .order = order};
    begin(s);
    return poulsback_frame_end_copy(s->w, &c, &s->colour, &s->job);
}
static int copy(struct scene *s)
{
    return copied(s, &s->texture[0], 0);
}
static int copy_within(struct scene *s)
{
    s->colour.gpu_va += SIZE / 2u * (4u * SIZE + 4u); /* to the lower right */
    return copied(s, &s->target, 0);
}
static int ordered_copy(struct scene *s)
{
    return copied(s, &s->texture[0], POULSBACK_FRAME_ORDERED | POULSBACK_FRAME_FROM_RIGHT);
}

static const struct form {
    const char *name;
    int (*build)(struct scene *);
    bool sgx535; /* it has this form, too */
    /* The job runs one program of the frame state's, which is made whole: only what the slot's own
     * words name counts. */
    bool slot;
} forms[] = {
    {"a frame without depth", plain, true, false},
    {"a depth that is dropped", with_depth, true, false},
    {"a depth that is stored", stored_depth, true, false},
    {"a depth that is loaded", loaded_depth, true, false},
    {"draws with programs and textures", gpu_draws, true, false},
    {"a frame over the old picture", old_picture, true, false},
    {"a frame that can be continued", continued, true, false},
    {"a frame over the old picture that can be continued", old_picture_continued, true, false},
    {"a second frame", second, true, false},
    {"one draw that is a copy", sampled_draw, true, false},
    {"a region", region, true, false},
    {"a twiddled target", twiddled, true, false},
    {"a split frame", split, true, false},
    {"a copy without a draw", copy, true, true},
    {"a copy within one buffer", copy_within, true, true},
    {"a copy in an order of its tiles", ordered_copy, false, true},
};

/* ---- the lists ---- */

static struct scene scene;
static void build(const struct form *f, enum sgx_use_core use)
{
    static const struct poulsback_frame_bo_ops ops = {NULL, alloc, fake_free, fake_idle};
    struct scene *const s = &scene;
    fake_reset();
    memcpy(places, next_va, sizeof(places));
    *s = (struct scene){.use = use};
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &s->pds));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 65536, &s->vertices));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &s->code));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &s->object));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &s->own_code));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &s->own_object));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &s->next_code));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &s->next_object));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4u * SIZE * SIZE, &s->target));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 4u * SIZE * SIZE, &s->depth));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_DEPTH, 8u * SIZE * SIZE, &s->scratch));
    CHECK(!alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &s->data));
    for (uint32_t i = 0; i < COUNT(s->texture); i++)
        CHECK(!alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4u * SIZE * SIZE, &s->texture[i]));
    s->colour = (struct poulsback_frame_buffer){.handle = s->target.handle,
                                                .stride = 4u * SIZE,
                                                .gpu_va = s->target.gpu_va,
                                                .size = s->target.size};
    s->zs = (struct poulsback_frame_buffer){.handle = s->depth.handle,
                                            .gpu_va = s->depth.gpu_va,
                                            .size = s->depth.size,
                                            .no_depth_store = true,
                                            .nostore_split = true};
    CHECK(!poulsback_frame_writer_create(&ops, use, &s->w));
    const int ret = f->build(s);
    CHECK(!ret == (use == SGX_USE_SGX545 || f->sgx535));
}
static bool listed(const struct poulsback_frame_job *job, uint32_t handle)
{
    for (uint32_t i = 0; i < job->bo_count; i++)
        if (job->bos[i].handle == handle)
            return true;
    return false;
}
/* The registers and the continuation name a buffer by its place in the list, where no word shows a
 * wrong one: each place has the buffer that belongs there. */
static void places_named(const struct scene *s)
{
    const struct poulsback_frame_job *const job = &s->job;
    const uint32_t depth = s->depth.handle, scratch = s->scratch.handle;
    const uint32_t count = job->ta_count + job->raster_count;
    for (uint32_t i = 0; i < count; i++) {
        const struct poulsback_submit_reg *const r =
            i < job->ta_count ? &job->ta[i] : &job->raster[i - job->ta_count];
        if (!r->bo)
            continue;
        CHECK(r->bo <= job->bo_count);
        const uint32_t is = job->bos[r->bo - 1u].handle;
        const bool object = is == s->object.handle || is == s->own_object.handle;
        if (r->offset == 0x238 || r->offset == 0xa5c)
            CHECK(is == s->pds.handle);
        else if (r->offset == 0x4c4)
            CHECK(object);
        else if (r->offset == 0xcb0)
            CHECK(is == depth || (job->raster_only && object));
        else
            CHECK(r->offset >= 0x484 && r->offset <= 0x490 &&
                  is == (s->zs.chain ? scratch : depth));
    }
    const uint32_t next = job->continuation & 0xffffffu;
    CHECK(!next || (next <= job->bo_count && job->bos[next - 1u].handle == s->own_object.handle));
}
/* The kernel lets the next reader of a buffer wait for a job that is flagged to write it. A frame's
 * depth buffer always is, a split frame's scratch only where the job stores into it. */
static void written(const struct scene *s)
{
    uint32_t targets = 0;
    for (uint32_t i = 0; i < s->job.bo_count; i++) {
        const uint32_t is = s->job.bos[i].handle;
        const bool stored = is == s->target.handle || is == s->depth.handle ||
                            (is == s->scratch.handle && s->zs.chain->store_scratch);
        CHECK(s->job.bos[i].flags == (stored ? POULSBACK_SUBMIT_BO_WRITE : 0u));
        targets += is == s->target.handle;
    }
    CHECK(targets == 1);
}
static void lists(const struct form *f, enum sgx_use_core use)
{
    static struct poulsback_frame_job job;
    uint8_t *words[64];
    moved = 0;
    build(f, use);
    if (use != SGX_USE_SGX545 && !f->sgx535) {
        poulsback_frame_abort(scene.w);
        poulsback_frame_writer_destroy(scene.w);
        return;
    }
    const uint32_t count = fake_count;
    uint32_t named = 0;
    job = scene.job;
    places_named(&scene);
    written(&scene);
    CHECK(count <= COUNT(words));
    for (uint32_t i = 0; i < count; i++) {
        words[i] = malloc((size_t)fakes[i].size);
        CHECK(words[i]);
        memcpy(words[i], fakes[i].bytes, (size_t)fakes[i].size);
    }
    poulsback_frame_writer_destroy(scene.w);
    for (uint32_t k = 0; k < count; k++) {
        moved = 1000u + k;
        build(f, use);
        CHECK(fake_count == count && scene.job.bo_count == job.bo_count &&
              !memcmp(scene.job.bos, job.bos, job.bo_count * sizeof(job.bos[0])));
        for (uint32_t i = 0; i < count; i++) {
            const bool slot = fakes[i].handle <= scene.object.handle;
            if (i == k || !listed(&job, fakes[i].handle) || (f->slot && !slot) ||
                !memcmp(words[i], fakes[i].bytes, (size_t)fakes[i].size))
                continue;
            if (!listed(&job, moved))
                fprintf(stderr,
                        "core %u, %s: buffer %u names %u of class %u, which is not listed\n", use,
                        f->name, fakes[i].handle, moved, fakes[k].bo_class);
            CHECK(listed(&job, moved));
            named++;
        }
        poulsback_frame_writer_destroy(scene.w);
    }
    CHECK(named > 3u);
    for (uint32_t i = 0; i < count; i++)
        free(words[i]);
}

int main(void)
{
    for (enum sgx_use_core use = SGX_USE_SGX535; use < SGX_USE_CORES; use++)
        for (uint32_t i = 0; i < COUNT(forms); i++)
            lists(&forms[i], use);
    fake_reset();
    printf("PASS %u checks\n", checks);
    return 0;
}

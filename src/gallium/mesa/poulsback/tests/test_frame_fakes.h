// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The frame writer fixtures' model (test_frame.c, test_frame_gpu.c and
 * test_vertex_upload.c). Fake buffers: a VA range per BO class, each size rounded
 * up to a power of two and the VA aligned to it like the kernel's, a CODE BO never
 * crossing a 512 KiB code bank window, handles from 1000 in allocation order;
 * fake_reset() frees every fake and restarts the ranges, before the first
 * allocation. A CODE fake has the writer's side and what the kernel stored: each new frame has the
 * noted changes stored through the kernel's check, which refuses none, and a fake that goes had
 * every change noted. The idle wait reports idle_error and counts its calls. A draw's
 * shape is a 64x64 window with depth, its program a vertex program of moves. */
#ifndef TEST_FRAME_FAKES_H
#define TEST_FRAME_FAKES_H
#include "poulsback_frame.h"
#include "poulsback_bo_uapi.h"
#include "test_code_write_model.h"
#include "sgx535_vertex.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x);                  \
            exit(1);                                                                               \
        }                                                                                          \
        checks++;                                                                                  \
    } while (0)
static unsigned checks;

struct fake {
    uint32_t handle, bo_class;
    uint64_t va, size;
    uint8_t *bytes, *stored;
    struct poulsback_code code;
    struct poulsback_frame_bo background_code, background_object;
    bool live;
};
#define FAKES 1024
static struct fake fakes[FAKES];
static uint32_t fake_count;
static uint64_t next_va[6];
static struct poulsback_code *fake_changed;
static inline void fake_code_write(void)
{
    for (; fake_changed; fake_changed = fake_changed->next) {
        struct poulsback_code *c = fake_changed;
        const struct fake *f = &fakes[c->handle - 1000u];
        struct poulsback_bo_code_write w = {.abi = POULSBACK_BO_ABI,
                                            .handle = c->handle,
                                            .offset = c->from,
                                            .size = c->to - c->from,
                                            .data = (uintptr_t)(c->map + c->from)};
        CHECK(f->live && c->from < c->to);
        const int refused = code_write_model(&w, f->stored, f->size);
        if (refused)
            fprintf(stderr, "refused at 0x%llx: 0x%08x\n", (unsigned long long)w.refused_offset,
                    w.refused_word);
        CHECK(!refused);
        c->from = c->to = 0;
    }
}
/* F goes: whatever the writer put into a CODE buffer was noted. */
static inline void fake_code_noted(const struct fake *f)
{
    fake_code_write();
    CHECK(!f->stored || !f->live || !memcmp(f->stored, f->bytes, (size_t)f->size));
}
static inline void fake_reset(void)
{
    static const uint64_t first_va[6] = {0x60000000u, 0x20000000u, 0x40000000u,
                                         0x50000000u, 0x70000000u, 0x34000000u};
    for (uint32_t i = 0; i < fake_count; i++)
        fake_code_noted(&fakes[i]);
    for (uint32_t i = 0; i < fake_count; i++)
        free(fakes[i].bytes), free(fakes[i].stored);
    fake_count = 0;
    memcpy(next_va, first_va, sizeof(next_va));
}
static inline int fake_alloc(void *data, uint32_t bo_class, uint64_t bytes,
                             struct poulsback_frame_bo *out)
{
    uint64_t size = 4096;
    struct fake *f;
    (void)data;
    while (size < bytes)
        size <<= 1;
    CHECK(fake_count < FAKES && bo_class < 6);
    f = &fakes[fake_count];
    f->va = (next_va[bo_class] + size - 1u) & ~(size - 1u);
    if (bo_class == POULSBACK_BO_CLASS_CODE && f->va / 0x80000u != (f->va + size - 1u) / 0x80000u)
        f->va = (f->va + 0x7ffffu) & ~UINT64_C(0x7ffff);
    next_va[bo_class] = f->va + size;
    f->handle = 1000u + fake_count++;
    f->bo_class = bo_class;
    f->size = size;
    f->bytes = calloc(1, size);
    f->live = true;
    f->background_code = f->background_object = (struct poulsback_frame_bo){0};
    f->stored = bo_class == POULSBACK_BO_CLASS_CODE ? calloc(1, size) : NULL;
    f->code = (struct poulsback_code){.list = &fake_changed, .handle = f->handle, .map = f->bytes};
    CHECK(f->bytes && (f->stored || bo_class != POULSBACK_BO_CLASS_CODE));
    *out = (struct poulsback_frame_bo){f->handle, f->va, f->size, f->bytes,
                                       f->stored ? &f->code : NULL};
    return 0;
}
/* Match the engine's four owners: each slot PDS has its own CODE and
 * background-object BOs, allocated before the writer can append anything. */
static inline void begin_slot(struct poulsback_frame_writer *w,
                              const struct poulsback_frame_bo *pds,
                              const struct poulsback_frame_bo *vertices)
{
    CHECK(pds->handle >= 1000u && pds->handle - 1000u < fake_count);
    struct fake *slot = &fakes[pds->handle - 1000u];
    CHECK(slot->live && slot->bo_class == POULSBACK_BO_CLASS_PDS);
    if (!slot->background_code.handle) {
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_CODE, 4096, &slot->background_code));
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PARAMETER, 4096, &slot->background_object));
    }
    fake_code_write();
    poulsback_frame_begin(w, pds, vertices, &slot->background_code, &slot->background_object);
}
static inline void fake_free(void *data, struct poulsback_frame_bo *bo)
{
    (void)data;
    for (uint32_t i = 0; i < fake_count; i++)
        if (fakes[i].handle == bo->handle) {
            fake_code_noted(&fakes[i]);
            fakes[i].live = false;
        }
    memset(bo, 0, sizeof(*bo));
}
static inline const struct fake *fake_handle(uint32_t handle)
{
    for (uint32_t i = 0; i < fake_count; i++)
        if (fakes[i].handle == handle && fakes[i].live)
            return &fakes[i];
    return NULL;
}
/* The LEN bytes at VA of a live fake, or NULL. */
static inline const uint8_t *fake_bytes(uint64_t va, uint32_t len)
{
    for (uint32_t i = 0; i < fake_count; i++)
        if (fakes[i].live && va >= fakes[i].va && va + len <= fakes[i].va + fakes[i].size)
            return fakes[i].bytes + (va - fakes[i].va);
    return NULL;
}
static unsigned idle_calls;
static int idle_error; /* what the next waits report */
static inline int fake_idle(void *data)
{
    (void)data;
    idle_calls++;
    return idle_error;
}

/* ---- draws ---- */

static const uint32_t uniforms[4] = {0x3f800000u, 0, 0x3f000000u, 0x3f800000u};
static inline poulsback_frame_shape shape(uint32_t interpolation)
{
    poulsback_frame_shape r;
    struct sgx535_window_mesh_request *m = &r.scene.foreground;
    bool uniform = interpolation == SGX535_WINDOW_MESH_NO_INPUT;
    memset(&r, 0, sizeof(r));
    *m = (struct sgx535_window_mesh_request){.version = SGX535_WINDOW_MESH_CLIP_VERSION,
                                             .profile = SGX535_WINDOW_MESH_PROFILE,
                                             .core_id = SGX535_ENGINE121_CORE_ID,
                                             .revision = SGX535_ENGINE121_REVISION,
                                             .width = 64,
                                             .height = 64,
                                             .order = SGX535_WINDOW_MESH_DEINDEXED,
                                             .interpolation = interpolation,
                                             .uniforms = uniform ? uniforms : NULL,
                                             .uniform_word_count = uniform ? 4 : 0};
    r.version = SGX535_DEPTH_WINDOW_MESH_GL_WINDOW_VERSION;
    r.format = SGX535_DEPTH_D24S8;
    r.scene.version = SGX535_WINDOW_MESH_GL_WINDOW_BACKGROUND_VERSION;
    r.scene.packed_background_argb = 0xff102030u;
    return r;
}

/* o0..o3 = pa0..pa3 (and with COLOR o4..o7 = pa4..pa7 × sa3): moves and MADs. */
static struct sgx535_vertex_code code[2];
static inline struct poulsback_frame_gpu_program program(bool color, uint64_t id)
{
    struct sgx535_vertex_instruction in[8];
    unsigned n = 0;
    for (unsigned c = 0; c < 4; c++)
        in[n++] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MOV,
            .output = (int8_t)c,
            .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)c}}};
    for (unsigned c = 0; color && c < 4; c++)
        in[n++] = (struct sgx535_vertex_instruction){
            .opcode = SGX535_VERTEX_MAD,
            .output = (int8_t)(4 + c),
            .source = {{SGX535_VERTEX_ATTRIBUTE, 0, 0, (uint16_t)(4 + c)},
                       {SGX535_VERTEX_CONSTANT, 0, 0, 3},
                       {SGX535_VERTEX_CONSTANT, 0, 0, 1}}};
    CHECK(sgx535_vertex_encode(in, n, color ? 8 : 4, &code[color]) == SGX535_VERTEX_OK);
    return (struct poulsback_frame_gpu_program){id, code[color].words,
                                                code[color].instruction_count, code[color].temps};
}

/* Prepares a draw of S and draws it, as the product does: a refused preparation, or its NO_FIT,
 * is returned and nothing is drawn. */
static inline int prepared(struct poulsback_frame_writer *w,
                           const struct poulsback_frame_prepare *item)
{
    const struct poulsback_frame_space space = {.items = item, .item_count = 1, .objects = 1};
    return poulsback_frame_prepare(w, &space, item, 1);
}
static inline int prepared_draw(struct poulsback_frame_writer *w, const poulsback_frame_shape *s,
                                const struct poulsback_frame_vertices *in)
{
    const struct poulsback_frame_prepare item = {
        .shape = s, .vertex_bytes = in->count * 16u, .isp_groups = in->isp_groups};
    const int ret = prepared(w, &item);
    return ret ? ret : poulsback_frame_draw(w, s, in);
}
static inline int prepare_gpu(struct poulsback_frame_writer *w, const poulsback_frame_shape *s,
                              const struct poulsback_frame_gpu_draw *d)
{
    const struct poulsback_frame_prepare item = {.shape = s, .gpu = d};
    return prepared(w, &item);
}
static inline int prepared_draw_gpu(struct poulsback_frame_writer *w,
                                    const poulsback_frame_shape *s,
                                    const struct poulsback_frame_gpu_draw *d)
{
    const int ret = prepare_gpu(w, s, d);
    return ret ? ret : poulsback_frame_draw_gpu(w, s, d);
}
#endif

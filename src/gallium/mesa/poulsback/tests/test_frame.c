// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The frame writer's words against recorded ones (docs/internals/mesa/frames.md#frame-writer).
 *
 * Synthetic frames in clip space (one to three draws: CPU draws of a uniform colour, GPU draws of a
 * flat or smooth one; with and without depth, from 1x1 to 2048x2048) are built into fake buffers.
 * The fixture then walks what the GPU reads: the register tables, the TA stream's header and
 * trailer and, entry by entry, each draw's part that comes from its state. Every register and word
 * must be the recorded one, and every address field must lead to the recorded bytes, recursively,
 * wherever the writer placed them. The rest of a GPU draw's entry (its programs, constants,
 * vertices and indices) is test_frame_gpu.c's. The records in test_frame_reference.h, one scene
 * for each draw, were taken from this driver's own output when its frame states still came from a
 * separate scene constructor, whose words that output was compared with; they are no capture of a
 * GPU. The writer is shared, so later frames reuse its state and templates. The first frame is also
 * compared after flipping, in turn, a vertex word, the first word of the pixel event the raster
 * table names and in each of the writer's code BOs that a record reaches (its code arenas' chunks,
 * the frame state's programs) the first word the walk compared; each flip must be found. The one
 * code BO that no record reaches holds the GPU draws' programs.
 *
 * usage: poulsback-frame-writer */
/* The release build sets NDEBUG (b_ndebug=true); this test checks with assert() and keeps it. */
#undef NDEBUG
#include "poulsback_frame.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_resource.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "test_frame_fakes.h"
#include "test_frame_reference.h"

#define CODE_VA 0x40000000u
#define TA_STREAM 0x238u /* the register that names the TA stream */

/* The fake buffers are test_frame_fakes.h's; the writer's own are marked. */
static bool written[FAKES];
static int writer_alloc(void *data, uint32_t bo_class, uint64_t bytes,
                        struct poulsback_frame_bo *out)
{
    (void)data;
    written[fake_count] = true;
    return fake_alloc(NULL, bo_class, bytes, out);
}

/* ---- the recorded spans against the writer's ---- */

/* The VA that WORD's address field of SHAPE names, for a target in the 256 MiB range TOP. A field
 * without the address's top bits names a buffer of that range. */
static bool decode(uint32_t shape, uint32_t top, uint32_t word, uint64_t *va)
{
    const struct ref_field *f = &ref_fields[shape];
    if (!f->bank) {
        const uint64_t bits = (uint64_t)(word & f->mask) >> f->left << f->right;
        const uint64_t covered = (uint64_t)f->mask >> f->left << f->right;
        for (uint32_t i = 0; i < fake_count; i++) {
            const uint64_t v = (fakes[i].va & ~covered) | bits;
            if (fakes[i].live && v >= fakes[i].va && v < fakes[i].va + fakes[i].size &&
                v >> 28 == top) {
                *va = v;
                return true;
            }
        }
        return false;
    }
    /* sgx535_pds_use_link_project's fields: bank, then 16-byte units. */
    const uint32_t bank = word & 0xfu,
                   units = ((word >> 4) & 0xfu) * 2048u + ((word >> 8) & 0x7ffu);
    if (bank < f->bank || (bank - f->bank) % 2u)
        return false;
    *va = CODE_VA + (uint64_t)(bank - f->bank) / 2u * 0x80000u + units * 16u;
    return true;
}

static uint32_t walked, compared;
struct pair {
    uint32_t span;
    uint64_t va;
};
static struct pair seen[4096];
static uint32_t seen_count;
static uint64_t target_va;
/* The recorded SPAN against the bytes at VA, and what its address fields name. */
static bool walk(uint32_t span, uint64_t va, const char *what)
{
    const struct ref_span *r = &ref_spans[span];
    const uint8_t *b = fake_bytes(va, r->bytes);
    for (uint32_t i = 0; i < seen_count; i++)
        if (seen[i].span == span && seen[i].va == va)
            return true;
    CHECK(seen_count < 4096);
    seen[seen_count++] = (struct pair){span, va};
    if (!b) {
        fprintf(stderr, "%s: span %u: no %u bytes at 0x%llx\n", what, span, r->bytes,
                (unsigned long long)va);
        return false;
    }
    walked++;
    for (uint32_t at = 0; at < r->bytes; at += 4) {
        const uint32_t n = r->bytes - at < 4 ? r->bytes - at : 4;
        uint32_t mask = 0, w = 0;
        memcpy(&w, b + at, n);
        for (uint32_t i = 0; i < r->links; i++)
            if (ref_links[r->link + i].at == at)
                mask |= ref_fields[ref_links[r->link + i].field].mask;
        compared++;
        if ((w & ~mask) != ref_words[r->word + at / 4u]) {
            fprintf(stderr, "%s: span %u word +%u (0x%llx): 0x%08x, recorded 0x%08x (mask %08x)\n",
                    what, span, at, (unsigned long long)(va + at), w, ref_words[r->word + at / 4u],
                    mask);
            return false;
        }
        for (uint32_t i = 0; i < r->links; i++) {
            const struct ref_link *l = &ref_links[r->link + i];
            const bool target = l->span == REF_TARGET;
            uint64_t to;
            if (l->at != at)
                continue;
            if (!decode(l->field, target ? (uint32_t)(target_va >> 28) : ref_spans[l->span].top, w,
                        &to)) {
                fprintf(stderr, "%s: span %u word +%u: 0x%08x decodes to no buffer\n", what, span,
                        at, w);
                return false;
            }
            if (target ? to != target_va : !walk(l->span, to, what)) {
                if (target)
                    fprintf(stderr, "%s: span %u word +%u: 0x%llx is not the target\n", what, span,
                            at, (unsigned long long)to);
                return false;
            }
        }
    }
    return true;
}

/* A register table: the recorded registers and values, and what the named buffers hold. */
static bool compare_regs(const struct ref_reg *p, uint32_t recorded,
                         const struct poulsback_submit_reg *regs, uint32_t count,
                         const struct poulsback_frame_job *job, uint64_t depth_va, const char *what)
{
    if (recorded != count) {
        fprintf(stderr, "%s: %u registers, recorded %u\n", what, count, recorded);
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        const struct poulsback_submit_reg *r = &regs[i];
        const struct fake *f;
        if (p[i].offset != r->offset || p[i].value != r->value ||
            (p[i].span == REF_PLAIN) != !r->bo) {
            fprintf(stderr, "%s: register %u: 0x%x = 0x%08x%s, recorded 0x%x = 0x%08x\n", what, i,
                    r->offset, r->value, r->bo ? " and a buffer" : "", p[i].offset, p[i].value);
            return false;
        }
        if (!r->bo)
            continue;
        CHECK(r->bo <= job->bo_count && (f = fake_handle(job->bos[r->bo - 1u].handle)));
        if (p[i].span == REF_DEPTH ? f->va != depth_va || r->bo_offset
                                   : !walk(p[i].span, f->va + r->bo_offset, what)) {
            fprintf(stderr, "%s: 0x%x names 0x%llx, not what is recorded\n", what, r->offset,
                    (unsigned long long)(f->va + r->bo_offset));
            return false;
        }
    }
    return true;
}
/* ---- the frames ---- */

enum { FLAT = SGX535_VARYING_FLAT_REPLICATED, SMOOTH = SGX535_VARYING_SMOOTH, SOLID = 0 };
#define DRAWS 3u
/* SOLID is a CPU draw of a uniform colour (no inputs: its own secondary program and event USE, its
 * own vertex USE), FLAT and SMOOTH GPU draws with a colour. The last draw is culled as CULL says.
 * NO_DEPTH makes it a frame without depth (its stream without the depth clear). A frame's record
 * has its place in the list. */
static const struct frame {
    const char *name;
    bool no_depth;
    uint32_t width, height, draws, input[DRAWS], cull;
} frames[] = {
    {"mixed", false, 64, 64, 3, {FLAT, SOLID, SMOOTH}, SGX535_WINDOW_MESH_CULL_CW},
    {"mixed, no depth", true, 64, 64, 3, {FLAT, SOLID, SMOOTH}, SGX535_WINDOW_MESH_CULL_CW},
    {"solid first", false, 64, 64, 3, {SOLID, FLAT, SMOOTH}, 0},
    {"solid last", false, 64, 64, 2, {SMOOTH, SOLID}, SGX535_WINDOW_MESH_CULL_CCW},
    {"solid", false, 64, 64, 1, {SOLID}, 0},
    {"flat", false, 64, 64, 1, {FLAT}, SGX535_WINDOW_MESH_CULL_CCW},
    {"solid, clockwise", false, 64, 64, 1, {SOLID}, SGX535_WINDOW_MESH_CULL_CW},
    {"flat, clockwise", false, 64, 64, 1, {FLAT}, SGX535_WINDOW_MESH_CULL_CW},
    {"smooth", false, 64, 64, 1, {SMOOTH}, SGX535_WINDOW_MESH_CULL_CCW},
    {"smooth, no depth", true, 64, 64, 1, {SMOOTH}, 0},
    {"solid 1x1", false, 1, 1, 1, {SOLID}, 0},
    {"smooth 63x17", false, 63, 17, 1, {SMOOTH}, 0},
    {"flat 97x31", false, 97, 31, 1, {FLAT}, 0},
    {"flat 97x31, no depth", true, 97, 31, 1, {FLAT}, 0},
    {"solid 300x300", false, 300, 300, 1, {SOLID}, 0},
    {"solid 1280x800, no depth", true, 1280, 800, 1, {SOLID}, 0},
    {"smooth 1280x800", false, 1280, 800, 1, {SMOOTH}, 0},
    {"smooth 2047x2047", false, 2047, 2047, 1, {SMOOTH}, 0},
    {"solid 2048x2048", false, 2048, 2048, 1, {SOLID}, 0},
    {"smooth 2048x16", false, 2048, 16, 1, {SMOOTH}, 0},
    {"flat 16x2048", false, 16, 2048, 1, {FLAT}, 0},
};
#define FRAMES (sizeof(frames) / sizeof(frames[0]))

static poulsback_frame_shape draws[DRAWS];
static void make(const struct frame *s)
{
    for (unsigned i = 0; i < s->draws; i++) {
        struct sgx535_window_mesh_request *m = &draws[i].scene.foreground;
        draws[i] = shape(s->input[i]);
        m->width = s->width;
        m->height = s->height;
        m->cull = i == s->draws - 1u ? s->cull : 0;
        draws[i].no_depth = s->no_depth;
    }
}
/* A CPU draw's clip positions, past the window and behind the near plane. */
static const uint32_t positions[3][4] = {{0xbfc00000u, 0xbf000000u, 0x3f000000u, 0x3f800000u},
                                         {0x3f400000u, 0xbf400000u, 0xbfe00000u, 0x3f800000u},
                                         {0xbf000000u, 0x3f800000u, 0x3e800000u, 0x3f800000u}};
/* What a GPU draw reads: its vertices and indices, zeros, are no part of the records. */
static struct poulsback_frame_bo source;
/* Draws S into the open frame. A flat draw has a pixel program of its own, whose state record
 * follows the recorded one (OWN_STATE bytes); a smooth one uses its state's. */
#define OWN_STATE 8u
#define GPU_TAIL 36u
static void draw_all(struct poulsback_frame_writer *w, const struct frame *s)
{
    static const uint32_t constants[4] = {0, 0x3f800000u, 0, 0x3f800000u};
    static const uint32_t words[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
    static const struct poulsback_frame_fragment own = {.id = (UINT64_C(1) << 63) | 1u,
                                                        .words = words,
                                                        .instruction_count = 2,
                                                        .temps = 2,
                                                        .primary = 4,
                                                        .iteration_count = 1,
                                                        .iteration = {0x09d0a00fu},
                                                        .constants = constants,
                                                        .constant_count = 4};
    static const struct poulsback_frame_vertices cpu = {.count = 3, .clip = positions[0]};
    const struct poulsback_frame_gpu_program vertex = program(true, 1);
    make(s);
    for (uint32_t i = 0; i < s->draws; i++) {
        const bool flat = s->input[i] == FLAT;
        const struct poulsback_frame_gpu_draw gpu = {
            .program = &vertex,
            .fragment = flat ? &own : NULL,
            .element_count = 2,
            .element = {{source.handle, source.gpu_va, 4, 32},
                        {source.handle, source.gpu_va + 16u, 4, 32}},
            .constants = constants,
            .constant_count = 4,
            .index_handle = source.handle,
            .index_address = source.gpu_va + 256u,
            .count = 3,
            .color = true,
            .flat = flat};
        CHECK(!(s->input[i] == SOLID ? prepared_draw(w, &draws[i], &cpu)
                                     : prepared_draw_gpu(w, &draws[i], &gpu)));
    }
}

/* ---- a frame against its record ---- */

_Static_assert(FRAMES == sizeof(ref_frames) / sizeof(ref_frames[0]), "a record for each frame");
static bool equal(const struct frame *s, const struct ref_frame *f,
                  const struct poulsback_frame_job *job, uint64_t depth_va)
{
    uint64_t at = 0;
    seen_count = 0;
    if (!compare_regs(ref_regs + f->ta, REF_TA_REGS, job->ta, job->ta_count, job, depth_va, "TA") ||
        !compare_regs(ref_regs + f->raster, REF_RASTER_REGS, job->raster, job->raster_count, job,
                      depth_va, "raster"))
        return false;
    for (uint32_t i = 0; i < job->ta_count; i++)
        if (job->ta[i].offset == TA_STREAM)
            at = fake_handle(job->bos[job->ta[i].bo - 1u].handle)->va + job->ta[i].bo_offset +
                 ref_spans[ref_regs[f->ta + i].span].bytes;
    CHECK(at);
    for (uint32_t i = 0; i < s->draws; i++) {
        if (!walk(f->draw[i], at, "draw"))
            return false;
        at += ref_spans[f->draw[i]].bytes;
        if (s->input[i] != SOLID)
            at += GPU_TAIL + (s->input[i] == FLAT ? OWN_STATE : 0);
    }
    return walk(f->trailer, at, "trailer");
}

static uint32_t mutations;
static void flip(uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    v = ~v;
    memcpy(p, &v, 4);
}
/* The writer's frame of S against its record REF. MUTATE also flips the words the header comment
 * names. */
static void frame(const struct frame *s, const struct ref_frame *ref,
                  struct poulsback_frame_writer *w, const struct poulsback_frame_bo *pds,
                  const struct poulsback_frame_bo *vertices, bool mutate)
{
    static struct poulsback_frame_job job;
    const uint32_t stride = (s->width * 4u + 127u) & ~127u;
    struct poulsback_frame_buffer target, depth;
    struct poulsback_frame_bo t, d;
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, (uint64_t)stride * s->height, &t));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH,
                      poulsback_frame_depth_bytes(s->width, s->height), &d));
    target = (struct poulsback_frame_buffer){t.handle, stride, t.gpu_va, t.size};
    depth = (struct poulsback_frame_buffer){d.handle, 0, d.gpu_va, d.size};
    target_va = t.gpu_va;
    begin_slot(w, pds, vertices);
    draw_all(w, s);
    CHECK(!poulsback_frame_end(w, &target, &depth, &job));
    CHECK(job.width == s->width && job.height == s->height);
    CHECK(equal(s, ref, &job, d.gpu_va) && walked && compared);
    printf("%s: %u draws: equal (%u spans, %u words)\n", s->name, s->draws, walked, compared);
    if (mutate) {
        /* Every flip must be found; each is undone before the next. The pixel event is the
         * raster table's (0xa5c); seen holds the spans the walk above compared, the vertices of
         * the CPU draw among them. */
        uint32_t found = 0, flips = 0, unreached = 0;
        uint8_t *at[2 + FAKES];
        for (uint32_t k = 0; k < seen_count; k++)
            if (seen[k].va >= vertices->gpu_va && seen[k].va < vertices->gpu_va + vertices->size) {
                at[flips++] = vertices->map + (seen[k].va - vertices->gpu_va) + 4u;
                break;
            }
        CHECK(flips == 1);
        for (uint32_t k = 0; k < job.raster_count; k++)
            if (job.raster[k].offset == 0xa5c) {
                const struct fake *f;
                CHECK(job.raster[k].bo && (f = fake_handle(job.bos[job.raster[k].bo - 1u].handle)));
                at[flips++] = f->bytes + job.raster[k].bo_offset;
            }
        CHECK(flips == 2);
        for (uint32_t i = 0; i < fake_count; i++) {
            uint64_t first = UINT64_MAX;
            bool listed = false;
            for (uint32_t k = 0; k < job.bo_count; k++)
                listed |= job.bos[k].handle == fakes[i].handle;
            if (!fakes[i].live || !written[i] || fakes[i].bo_class != POULSBACK_BO_CLASS_CODE ||
                !listed)
                continue;
            for (uint32_t k = 0; k < seen_count; k++)
                if (seen[k].va >= fakes[i].va && seen[k].va < fakes[i].va + fakes[i].size &&
                    seen[k].va < first)
                    first = seen[k].va;
            if (first == UINT64_MAX)
                unreached++;
            else
                at[flips++] = fakes[i].bytes + (first - fakes[i].va);
        }
        CHECK(flips > 2 && unreached == 1);
        for (uint32_t i = 0; i < flips; i++) {
            flip(at[i]);
            fprintf(stderr, "(mutation %u: expect one mismatch line)\n", i);
            found += !equal(s, ref, &job, d.gpu_va);
            flip(at[i]);
        }
        CHECK(found == flips && equal(s, ref, &job, d.gpu_va));
        printf("%s: %u mutations found\n", s->name, found);
        mutations += found;
    }
    walked = compared = 0;
    fake_free(NULL, &t);
    fake_free(NULL, &d);
}
int main(void)
{
    const struct poulsback_frame_bo_ops ops = {NULL, writer_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds[2], vertices[2];
    unsigned runs = 0;
    fake_reset();
    CHECK(!poulsback_frame_writer_create(&ops, &w));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, 4096, &source));
    for (unsigned i = 0; i < 2; i++) {
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds[i]));
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES,
                          &vertices[i]));
    }
    for (; runs < FRAMES; runs++)
        frame(&frames[runs], &ref_frames[runs], w, &pds[runs % 2], &vertices[runs % 2], !runs);
    CHECK(mutations > 1);
    poulsback_frame_writer_destroy(w);
    printf("poulsback-frame-writer: %u frames equal, %u mutations found\n", runs, mutations);
    return 0;
}

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The frame writer against the ordered constructor (docs/internals/mesa/frames.md#frame-writer).
 *
 * Six synthetic frames (a flat colour draw, a uniform colour draw and the
 * colour draw again; legacy and F32, in window and clip space, with and
 * without depth) are each built twice into fake buffers: by the ordered
 * constructor and bind, and by the writer. The fixture then walks what the GPU
 * reads, from the register tables: every word must be equal, except relocated
 * fields, whose two targets must again be equal over the relocation's span,
 * recursively (the constructor's relocations name every address). The writer
 * is shared, so later frames reuse its state and templates. The first frame is
 * also compared after flipping, in turn, a vertex word, the first word of the
 * pixel event the raster table names and in each of the writer's code BOs the
 * job lists (its code arenas' chunks, the frame state's programs) the first
 * word the walk compared: the walk must reach every such BO, at least one is
 * flipped, and each flip must be found.
 *
 * usage: poulsback-frame-writer */
/* The release build sets NDEBUG (b_ndebug=true); this test checks with assert() and keeps it. */
#undef NDEBUG
#include "poulsback_frame.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_resource.h"
#include "sgx535_mesh.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "test_frame_fakes.h"

#define CODE_VA 0x40000000u
#define PARAMETER_VA 0x30000000u

/* The fake buffers are test_frame_fakes.h's; the writer's own are marked. */
static bool written[FAKES];
static int writer_alloc(void *data, uint32_t bo_class, uint64_t bytes,
                        struct poulsback_frame_bo *out)
{
    (void)data;
    written[fake_count] = true;
    return fake_alloc(NULL, bo_class, bytes, out);
}

/* ---- the ordered constructor's frame, as VA-placed bytes and relocations ---- */

struct oracle_reloc {
    uint64_t word_va, target_va;
    uint32_t span, mask, right_shift, left_shift, kind, data_master;
};
enum { OFFSET, USE_BANK, USE_ENTRY };
struct region {
    uint64_t va;
    uint32_t len;
    const uint8_t *bytes;
};
static struct {
    struct region region[256];
    uint32_t regions, relocs;
    struct oracle_reloc reloc[1024];
    uint64_t target_va, target_size, depth_va;
    bool no_depth; /* the writer's stream opens with the legacy mask, else its depth clear */
} old;
static const uint8_t *old_bytes(uint64_t va, uint32_t len)
{
    for (uint32_t i = 0; i < old.regions; i++)
        if (va >= old.region[i].va && va + len <= old.region[i].va + old.region[i].len)
            return old.region[i].bytes + (va - old.region[i].va);
    return NULL;
}
static uint32_t word(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

/* NEW_WORD's target VA for relocation R (and the word's other fields). A
 * field without the address's top bits names a buffer of the old target's
 * class (its VA range). */
static bool decode(const struct oracle_reloc *r, uint32_t new_word, uint64_t *va)
{
    if (r->kind == OFFSET) {
        uint64_t bits = ((uint64_t)(new_word & r->mask) >> r->left_shift) << r->right_shift;
        uint64_t covered = ((uint64_t)r->mask >> r->left_shift) << r->right_shift;
        for (uint32_t i = 0; i < fake_count; i++) {
            uint64_t v = (fakes[i].va & ~covered) | bits;
            if (fakes[i].live && v >= fakes[i].va && v < fakes[i].va + fakes[i].size &&
                v >> 28 == r->target_va >> 28) {
                *va = v;
                return true;
            }
        }
        return false;
    }
    /* sgx535_pds_use_link_project's fields: bank, then 16-byte units. */
    uint32_t bank = new_word & 0xfu,
             units = ((new_word >> 4) & 0xfu) * 2048u + ((new_word >> 8) & 0x7ffu);
    if (bank < 3u + r->data_master || (bank - 3u - r->data_master) % 2u)
        return false;
    *va = CODE_VA + (uint64_t)(bank - 3u - r->data_master) / 2u * 0x80000u + units * 16u;
    return true;
}

/* The writer's deliberate differences from the legacy stream: it opens with one of the legacy
 * stream's two entries, the depth clear (legacy bytes 28 to 56) in a frame with depth, else the
 * mask (bytes 0 to 28); that entry's INDEXLIST (word 0 at byte 8) sets IDXPRES3 and sends the
 * WRAPCOUNT word after the list's word 2, at byte 20; its draws' lists (from byte 56 of the
 * legacy stream) carry the partition fields of words 2, 4 and 5. */
#define LIST_AT 8u
#define DRAWS_AT 56u
#define WRAP_AT 20u
#define CLEAR_AT 28u
#define LIST_PRES3 (1u << 23)
#define WRAPCOUNT 0x003fffffu
static uint32_t walked, compared;
struct pair {
    uint64_t old_va, new_va;
    uint32_t len;
};
static struct pair seen[4096];
static uint32_t seen_count;
static bool walk(uint64_t old_va, uint64_t new_va, uint32_t len, const char *what);
static bool walk(uint64_t old_va, uint64_t new_va, uint32_t len, const char *what)
{
    const uint8_t *a = old_bytes(old_va, len), *b = fake_bytes(new_va, len);
    for (uint32_t i = 0; i < seen_count; i++)
        if (seen[i].old_va == old_va && seen[i].new_va == new_va && seen[i].len >= len)
            return true;
    if (seen_count < 4096)
        seen[seen_count++] = (struct pair){old_va, new_va, len};
    if (!a || !b) {
        fprintf(stderr, "%s: no bytes: old 0x%llx (%p) new 0x%llx (%p) len %u\n", what,
                (unsigned long long)old_va, (const void *)a, (unsigned long long)new_va,
                (const void *)b, len);
        return false;
    }
    walked++;
    for (uint32_t at = 0; at < len; at += 4) {
        uint32_t mask = len - at < 4 ? ~0u << 8u * (len - at) : 0;
        uint32_t ow = 0, nw = 0;
        memcpy(&ow, a + at, len - at < 4 ? len - at : 4);
        memcpy(&nw, b + at, len - at < 4 ? len - at : 4);
        for (uint32_t i = 0; i < old.relocs; i++)
            if (old.reloc[i].word_va == old_va + at)
                mask |= old.reloc[i].mask;
        compared++;
        if ((ow ^ nw) & ~mask) {
            fprintf(stderr, "%s: word +%u (old 0x%llx new 0x%llx): 0x%08x != 0x%08x (mask %08x)\n",
                    what, at, (unsigned long long)(old_va + at), (unsigned long long)(new_va + at),
                    ow, nw, mask);
            return false;
        }
        for (uint32_t i = 0; i < old.relocs; i++) {
            const struct oracle_reloc *r = &old.reloc[i];
            uint64_t target;
            if (r->word_va != old_va + at || r->kind == USE_BANK)
                continue;
            if (!decode(r, nw, &target)) {
                fprintf(stderr, "%s: word +%u: 0x%08x decodes to no buffer\n", what, at, nw);
                return false;
            }
            if (r->target_va >= old.target_va && r->target_va < old.target_va + old.target_size) {
                /* The target: the same buffer in both builds. */
                if (target != r->target_va) {
                    fprintf(stderr, "%s: word +%u: target 0x%llx != 0x%llx\n", what, at,
                            (unsigned long long)target, (unsigned long long)r->target_va);
                    return false;
                }
                continue;
            }
            if (!walk(r->target_va, target, r->span, what))
                return false;
        }
    }
    return true;
}

static void old_reloc(uint64_t word_va, uint64_t target_va, uint32_t span, uint32_t mask,
                      uint32_t rs, uint32_t ls, uint32_t kind, uint32_t dm)
{
    CHECK(old.relocs < 1024);
    old.reloc[old.relocs++] =
        (struct oracle_reloc){word_va, target_va, span, mask, rs, ls, kind, dm};
}
static uint32_t packet_kind(uint32_t k)
{
    return k == SGX535_PACKET_DRI_OFFSET ? OFFSET
           : k == SGX535_PACKET_USE_BANK ? USE_BANK
                                         : USE_ENTRY;
}

/* The engine's bind() for the ordered frame, into fake slot buffers. */
static void old_frame(const struct sgx535_depth_window_mesh_single_sample_request *r, uint32_t n,
                      bool f32, const struct poulsback_frame_buffer *target,
                      const struct poulsback_frame_buffer *depth,
                      const struct sgx535_depth_window_mesh_ordered_bound_view **out_view,
                      void **owners)
{
    struct sgx535_depth_window_mesh_ordered *source = NULL;
    struct sgx535_depth_window_mesh_ordered_bound *bound = NULL;
    const struct sgx535_depth_window_mesh_ordered_view *v;
    const struct sgx535_depth_window_mesh_ordered_bound_view *b;
    struct sgx535_depth_window_mesh_ordered_bind_sizes sizes;
    struct sgx535_depth_window_mesh_binding bind;
    struct poulsback_frame_bo bo[5];
    uint32_t bytes;
    void *scratch;
    CHECK(!sgx535_depth_window_mesh_ordered_workspace(r, n, &bytes));
    scratch = malloc(bytes);
    CHECK(scratch);
    CHECK(!sgx535_depth_window_mesh_ordered_create(r, n, f32, &source, scratch, bytes));
    free(scratch);
    v = sgx535_depth_window_mesh_ordered_view(source);
    static const uint32_t classes[5] = {POULSBACK_BO_CLASS_PDS, POULSBACK_BO_CLASS_CODE,
                                        POULSBACK_BO_CLASS_CODE, POULSBACK_BO_CLASS_GENERAL,
                                        POULSBACK_BO_CLASS_PARAMETER};
    for (unsigned i = 0; i < 5; i++) {
        uint64_t need = i == 4 ? 4096 : v->requirements[i].minimum_bytes;
        CHECK(!fake_alloc(NULL, classes[i], need < 4096 ? 4096 : need, &bo[i]));
    }
    memset(&bind, 0, sizeof(bind));
    bind.scene.epoch = 1;
    for (unsigned i = 0; i < 4; i++)
        bind.scene.roles[i] = (struct sgx535_task_launch_role){
            bo[i].handle, bo[i].gpu_va, bo[i].size, v->requirements[i].access, 0};
    bind.scene.roles[SGX535_TASK_SCENE] = (struct sgx535_task_launch_role){
        (UINT64_C(1) << 32) | 4, 0x4c000000u,
        (v->requirements[SGX535_TASK_SCENE].minimum_bytes + 4095u) & ~4095u,
        v->requirements[SGX535_TASK_SCENE].access, 0};
    bind.scene.roles[SGX535_TASK_TARGET] =
        (struct sgx535_task_launch_role){target->handle, target->gpu_va, target->size,
                                         v->requirements[SGX535_TASK_TARGET].access, 0};
    bind.scene.roles[SGX535_TASK_DPM_TABLES] = (struct sgx535_task_launch_role){
        (UINT64_C(1) << 32) | 6, 0x48000000u,
        (v->requirements[SGX535_TASK_DPM_TABLES].minimum_bytes + 4095u) & ~4095u,
        v->requirements[SGX535_TASK_DPM_TABLES].access, 0};
    bind.scene.roles[SGX535_TASK_DPM_PARAMETERS] =
        (struct sgx535_task_launch_role){(UINT64_C(1) << 32) | 7, PARAMETER_VA, 0x02000000u,
                                         v->requirements[SGX535_TASK_DPM_PARAMETERS].access, 0};
    bind.scene.bank_index[0] = 3u + 2u * (uint32_t)((bo[1].gpu_va - CODE_VA) / 0x80000u);
    bind.scene.bank_index[1] = 4u + 2u * (uint32_t)((bo[2].gpu_va - CODE_VA) / 0x80000u);
    bind.background = (struct sgx535_background_binding){
        .epoch = 1,
        .parameter_storage_id = (UINT64_C(1) << 32) | 7,
        .fragment_bank_index = bind.scene.bank_index[1],
        .pds_exec_base = 0x20000000u,
        .bif_3d_req_base = PARAMETER_VA,
        .parameter_va = PARAMETER_VA,
        .parameter_bytes = 0x02000000u,
        .resources = {{bo[2].handle, bo[2].gpu_va, bo[2].size, SGX535_BACKGROUND_USE, 1},
                      {bo[0].handle, bo[0].gpu_va, bo[0].size, SGX535_BACKGROUND_PDS, 1},
                      {bo[4].handle, bo[4].gpu_va, bo[4].size, SGX535_BACKGROUND_RASTGEOM, 1}}};
    bind.depth =
        (struct sgx535_depth_window_mesh_owner){depth->handle, depth->gpu_va, depth->size, 3, 0};
    CHECK(!sgx535_depth_window_mesh_ordered_bind_sizes(r, n, &sizes));
    scratch = malloc(sizes.workspace_bytes);
    CHECK(scratch);
    int ret = sgx535_depth_window_mesh_ordered_bind(r, n, source, &bind, &bound, scratch,
                                                    sizes.workspace_bytes);
    if (ret)
        fprintf(stderr, "ordered bind: %d\n", ret);
    CHECK(!ret);
    b = sgx535_depth_window_mesh_ordered_bound_view(bound);
    free(scratch);
    CHECK(b);
    /* Bytes and relocations in VA space. */
    memset(&old, 0, sizeof(old));
    old.target_va = target->gpu_va;
    old.target_size = target->size;
    old.depth_va = depth->gpu_va;
    old.no_depth = r[0].mesh.no_depth;
    for (uint32_t i = 0; i < v->section_count; i++) {
        const struct sgx535_window_mesh_section *s = &v->sections[i];
        CHECK(old.regions < 256 && s->role < 4);
        old.region[old.regions++] = (struct region){bo[s->role].gpu_va + s->resource_byte_offset,
                                                    s->byte_count, b->bytes + s->byte_offset};
    }
    for (uint32_t i = 0; i < v->relocation_count; i++) {
        const struct sgx535_task_packet_reloc *x = &v->relocations[i];
        const struct sgx535_window_mesh_section *s = &v->sections[x->section];
        old_reloc(bo[s->role].gpu_va + s->resource_byte_offset + x->section_byte_offset,
                  bind.scene.roles[x->role].gpu_va_bytes + x->resource_byte_offset, x->span_bytes,
                  x->mask, x->right_shift, x->left_shift, packet_kind(x->kind),
                  x->role == SGX535_TASK_USE_FRAGMENT);
    }
    {
        /* What the writer's lists have and the legacy stream's have not: IDXPRES3 in the first,
         * and in every draw's list the partition fields of words 2, 4 and 5 (the header's two
         * lists, up to byte 56, keep the legacy zeros). */
        const struct sgx535_window_mesh_section *ta = &v->sections[v->ta_stream_section];
        const uint8_t *stream = b->bytes + ta->byte_offset;
        uint64_t va = bo[ta->role].gpu_va + ta->resource_byte_offset;
        uint32_t draw = 0;
        old_reloc(va + (old.no_depth ? 0 : CLEAR_AT) + LIST_AT, 0, 0, LIST_PRES3, 0, 0, USE_BANK,
                  0);
        for (uint32_t at = DRAWS_AT; at < ta->byte_count && word(stream + at) >> 30 != 3u;) {
            if (word(stream + at) >> 30 == 1u) {
                at += 8u;
                continue;
            }
            CHECK(word(stream + at) >> 30 == 2u && at + 20u <= ta->byte_count && draw < n);
            /* Word 5: advance 24:23, and for a vertex of position alone (4 dwords) the size
             * 31:25 too (2 -> 1 in 16-byte units). */
            old_reloc(va + at + 8u, 0, 0, 0xf0000000u, 0, 0, USE_BANK, 0);
            old_reloc(va + at + 12u, 0, 0, 0xf0000000u, 0, 0, USE_BANK, 0);
            old_reloc(va + at + 16u, 0, 0,
                      r[draw++].mesh.scene.foreground.interpolation == SGX535_WINDOW_MESH_NO_INPUT
                          ? 0x07800000u
                          : 0x01800000u,
                      0, 0, USE_BANK, 0);
            at += 20u;
        }
    }
    const struct sgx535_background_image *bg = &b->background.image;
    for (uint32_t i = 0; i < bg->section_count; i++) {
        const struct sgx535_background_section *s = &bg->sections[i];
        CHECK(old.regions < 256);
        old.region[old.regions++] = (struct region){
            bind.background.resources[s->role - 1].gpu_va_bytes + s->resource_offset, s->byte_count,
            bg->bytes + s->byte_offset};
    }
    for (uint32_t i = 0; i < bg->relocation_count; i++) {
        const struct sgx535_background_reloc *x = &bg->relocations[i];
        const struct sgx535_background_section *s = &bg->sections[x->section];
        old_reloc(bind.background.resources[s->role - 1].gpu_va_bytes + s->resource_offset +
                      x->section_offset,
                  bind.background.resources[x->role - 1].gpu_va_bytes + x->resource_offset,
                  x->span_bytes, x->mask, x->kind == SGX535_BACKGROUND_OFFSET ? x->right_shift : 0,
                  0,
                  x->kind == SGX535_BACKGROUND_OFFSET     ? OFFSET
                  : x->kind == SGX535_BACKGROUND_USE_BANK ? USE_BANK
                                                          : USE_ENTRY,
                  1);
    }
    *out_view = b;
    owners[0] = source;
    owners[1] = bound;
}

/* The two register tables: equal plain values, equal reachable words. */
static bool compare_regs(const struct sgx535_task_launch_stage_plan *p,
                         const struct poulsback_submit_reg *regs, uint32_t count,
                         const struct poulsback_frame_job *job,
                         const struct sgx535_depth_window_mesh_ordered_bound_view *b,
                         const char *what)
{
    const struct sgx535_depth_window_mesh_ordered_view *v = b->source;
    if (p->count != count) {
        fprintf(stderr, "%s: %u registers, the writer %u\n", what, p->count, count);
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        const struct sgx535_engine121_action *a = &p->actions[i];
        const struct poulsback_submit_reg *r = &regs[i];
        const struct fake *f;
        uint64_t va;
        if (a->offset != r->offset) {
            fprintf(stderr, "%s: register %u: 0x%x != 0x%x\n", what, i, a->offset, r->offset);
            return false;
        }
        if (!r->bo) {
            if (a->value != r->value) {
                fprintf(stderr, "%s: 0x%x = 0x%08x, the writer 0x%08x\n", what, a->offset, a->value,
                        r->value);
                return false;
            }
            continue;
        }
        CHECK(r->bo <= job->bo_count && (f = fake_handle(job->bos[r->bo - 1u].handle)));
        va = f->va + r->bo_offset;
        if (a->offset == 0x238) {
            /* the words of the one legacy entry the writer opens with (the depth clear from
             * CLEAR_AT with depth, else the mask from 0) before and after the WRAPCOUNT word,
             * which the legacy stream lacks, then the draws from DRAWS_AT */
            const uint32_t bytes = v->sections[v->ta_stream_section].byte_count;
            const uint8_t *wrap = fake_bytes(va + WRAP_AT, 4);
            const uint64_t first = a->value + (old.no_depth ? 0 : CLEAR_AT);
            if (!wrap || word(wrap) != WRAPCOUNT || !walk(first, va, WRAP_AT, "TA stream") ||
                !walk(first + WRAP_AT, va + WRAP_AT + 4u, CLEAR_AT - WRAP_AT, "TA stream") ||
                !walk(a->value + DRAWS_AT, va + CLEAR_AT + 4u, bytes - DRAWS_AT, "TA stream"))
                return false;
        } else if (a->offset == 0xa5c) {
            if (!walk(a->value, va, v->sections[v->event_pds_section].byte_count, "pixel event"))
                return false;
        } else if (a->offset == 0x4c4) {
            uint64_t old_va = PARAMETER_VA + ((uint64_t)(a->value & 0xffffffu) << 4);
            if ((a->value & 0x3f000000u) != r->value || !walk(old_va, va, 68, "background"))
                return false;
        } else if (f->va != old.depth_va || r->bo_offset) {
            fprintf(stderr, "%s: 0x%x names 0x%llx, not the depth buffer\n", what, a->offset,
                    (unsigned long long)va);
            return false;
        }
    }
    return true;
}

static bool equal(const struct sgx535_depth_window_mesh_ordered_bound_view *b,
                  const struct poulsback_frame_job *job)
{
    seen_count = 0;
    return compare_regs(&b->stages[SGX535_TASK_LAUNCH_TA], job->ta, job->ta_count, job, b, "TA") &&
           compare_regs(&b->stages[SGX535_TASK_LAUNCH_RASTER], job->raster, job->raster_count, job,
                        b, "raster");
}
/* The ordered constructor's and the writer's frame of R; the writer reads each
 * draw's vertices from its request (clip W as window 1/W: the same family).
 * MUTATE also flips the words the header comment names. */
static uint32_t mutations;
static void flip(uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    v = ~v;
    memcpy(p, &v, 4);
}
static void frame(const char *what, const char *note,
                  const struct sgx535_depth_window_mesh_single_sample_request *r, uint32_t n,
                  bool f32, uint32_t stride, struct poulsback_frame_writer *w,
                  const struct poulsback_frame_bo *pds, const struct poulsback_frame_bo *vertices,
                  bool mutate)
{
    static struct poulsback_frame_job job;
    const struct sgx535_depth_window_mesh_ordered_bound_view *b;
    const struct sgx535_window_mesh_request *m0 = &r[0].mesh.scene.foreground;
    struct poulsback_frame_buffer target, depth;
    struct poulsback_frame_bo t, d;
    uint32_t count = 0;
    void *owners[2];
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, (uint64_t)stride * m0->height, &t));
    CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_DEPTH,
                      poulsback_frame_depth_bytes(m0->width, m0->height), &d));
    target = (struct poulsback_frame_buffer){t.handle, stride, t.gpu_va, t.size};
    depth = (struct poulsback_frame_buffer){d.handle, 0, d.gpu_va, d.size};
    old_frame(r, n, f32, &target, &depth, &b, owners);
    /* The writer, from the same draws. */
    begin_slot(w, pds, vertices);
    for (uint32_t i = 0; i < n; i++) {
        const struct sgx535_window_mesh_request *m = &r[i].mesh.scene.foreground;
        struct poulsback_frame_vertices in = {m->vertex_count,
                                              m->vertices[0].window_xyz_reciprocal_w,
                                              &m->vertices[0].window_xyz_reciprocal_w[3],
                                              m->vertices[0].rgba,
                                              sizeof(m->vertices[0]) / 4u,
                                              sizeof(m->vertices[0]) / 4u,
                                              sizeof(m->vertices[0]) / 4u};
        CHECK(!poulsback_frame_draw(w, &r[i], &in));
        count += m->vertex_count;
    }
    CHECK(!poulsback_frame_end(w, &target, &depth, &job));
    CHECK(job.width == m0->width && job.height == m0->height);
    CHECK(equal(b, &job) && walked && compared);
    printf("%s%s: %u draws, %u vertices, %s: equal (%u regions, %u words)\n", what, note, n, count,
           f32 ? "F32" : "legacy", walked, compared);
    if (mutate) {
        /* Every flip must be found; each is undone before the next. The pixel event is the
         * raster table's (0xa5c); seen holds the spans the walk above compared. */
        uint32_t found = 0, flips = 1;
        uint8_t *at[2 + FAKES] = {vertices->map + 4};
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
                if (seen[k].new_va >= fakes[i].va && seen[k].new_va < fakes[i].va + fakes[i].size &&
                    seen[k].new_va < first)
                    first = seen[k].new_va;
            CHECK(first != UINT64_MAX);
            at[flips++] = fakes[i].bytes + (first - fakes[i].va);
        }
        CHECK(flips > 2);
        for (uint32_t i = 0; i < flips; i++) {
            flip(at[i]);
            fprintf(stderr, "(mutation %u: expect one mismatch line)\n", i);
            found += !equal(b, &job);
            flip(at[i]);
        }
        CHECK(found == flips && equal(b, &job));
        printf("%s%s: %u mutations found\n", what, note, found);
        mutations += found;
    }
    walked = compared = 0;
    sgx535_depth_window_mesh_ordered_bound_destroy(owners[1]);
    sgx535_depth_window_mesh_ordered_destroy(owners[0]);
}
/* A flat colour draw, a uniform colour draw (no inputs: its own secondary
 * program and event USE, its own vertex USE) and the colour draw again, 64x64
 * with depth; F32 gives the colour draws W 1/2. CLIP makes them clip-space
 * draws: positions past the window and behind the near plane, W 2 in F32, the
 * last draw culled clockwise. NO_DEPTH makes it a frame without depth (its
 * stream without the depth clear). */
static void synthetic(bool f32, bool clip, bool no_depth, struct poulsback_frame_writer *w,
                      const struct poulsback_frame_bo *pds,
                      const struct poulsback_frame_bo *vertices, bool mutate)
{
    static struct sgx535_depth_window_mesh_single_sample_request r[3];
    static struct sgx535_window_mesh_vertex v[3][6];
    static uint32_t ix[6] = {0, 1, 2, 3, 4, 5};
    static const uint32_t corner[6][2] = {
        {0, 0},           {0x42800000u, 0},           {0, 0x42800000u},
        {0x42800000u, 0}, {0x42800000u, 0x42800000u}, {0, 0x42800000u}};
    memset(v, 0, sizeof(v));
    for (unsigned i = 0; i < 3; i++) {
        struct sgx535_window_mesh_request *m = &r[i].mesh.scene.foreground;
        bool uniform = i == 1;
        unsigned n = uniform ? 3 : 6;
        for (unsigned j = 0; j < n; j++) {
            static const uint32_t clip_xyz[6][3] = {
                {0xbfc00000u, 0xbf000000u, 0x3f000000u}, {0x3f400000u, 0xbf400000u, 0xbfe00000u},
                {0xbf000000u, 0x3f800000u, 0x3e800000u}, {0x40100000u, 0xbe800000u, 0},
                {0x3f000000u, 0x3fc00000u, 0x3f400000u}, {0xbf800000u, 0x3f000000u, 0xbe000000u}};
            v[i][j].window_xyz_reciprocal_w[0] = clip ? clip_xyz[j][0] : corner[j][0];
            v[i][j].window_xyz_reciprocal_w[1] = clip ? clip_xyz[j][1] : corner[j][1];
            v[i][j].window_xyz_reciprocal_w[2] =
                clip ? clip_xyz[j][2] : 0x3f000000u - i * 0x00100000u;
            v[i][j].window_xyz_reciprocal_w[3] =
                f32 && !uniform ? (clip ? 0x40000000u : 0x3f000000u) : 0x3f800000u;
            if (!uniform) {
                v[i][j].rgba[i == 0 ? 0 : 1] = 0x3f800000u;
                v[i][j].rgba[3] = 0x3f800000u;
            }
        }
        r[i] = shape(uniform ? SGX535_WINDOW_MESH_NO_INPUT : SGX535_VARYING_FLAT_REPLICATED);
        m->vertices = v[i];
        m->indices = ix;
        m->vertex_count = m->index_count = n;
        if (clip)
            m->cull = i == 2 ? SGX535_WINDOW_MESH_CULL_CW : SGX535_WINDOW_MESH_CULL_NONE;
        else
            m->version = SGX535_WINDOW_MESH_VERSION;
        r[i].mesh.no_depth = no_depth;
    }
    frame(no_depth ? "synthetic without depth"
          : clip   ? "synthetic clip-space"
                   : "synthetic",
          f32 ? " (F32)" : " (legacy)", r, 3, f32, 256, w, pds, vertices, mutate);
}

int main(void)
{
    const struct poulsback_frame_bo_ops ops = {NULL, writer_alloc, fake_free, fake_idle};
    struct poulsback_frame_writer *w;
    struct poulsback_frame_bo pds[2], vertices[2];
    unsigned runs = 0;
    fake_reset();
    CHECK(!poulsback_frame_writer_create(&ops, &w));
    for (unsigned i = 0; i < 2; i++) {
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_PDS, POULSBACK_FRAME_PDS_BYTES, &pds[i]));
        CHECK(!fake_alloc(NULL, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_VERTEX_BYTES,
                          &vertices[i]));
    }
    for (unsigned f32 = 0; f32 < 4; f32++, runs++)
        synthetic(f32 & 1, f32 >> 1, false, w, &pds[runs % 2], &vertices[runs % 2], !runs);
    for (unsigned f32 = 0; f32 < 2; f32++, runs++)
        synthetic(f32, false, true, w, &pds[runs % 2], &vertices[runs % 2], false);
    CHECK(mutations > 1);
    poulsback_frame_writer_destroy(w);
    printf("poulsback-frame-writer: %u frames equal, %u mutations found\n", runs, mutations);
    return 0;
}

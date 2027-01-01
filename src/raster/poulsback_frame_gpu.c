// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The frame writer's GPU side (poulsback_frame.h). */
#include "poulsback_frame_private.h"
#include "poulsback_refuse.h"
#include "sgx535_isp_words.h"
#include "sgx535_pds_words.h"
#include "sgx535_pixel_pds.h"
#include "sgx535_vertex.h"
#include "sgx535_fs.h"
#include <errno.h>
#include <string.h>

void poulsback_frame_fragment_init(const struct sgx535_fs_variant *v, uint64_t id,
                                   const uint32_t *constants, struct poulsback_frame_fragment *out)
{
    memset(out, 0, sizeof(*out));
    out->id = id, out->words = v->words, out->instruction_count = v->instruction_count;
    out->temps = v->temps, out->phase2 = v->phase2, out->primary = v->primary;
    out->per_instance = v->per_instance;
    out->iteration_count = v->no_color ? 0 : v->iteration_count;
    out->constants = constants, out->constant_count = v->no_color ? 0 : v->constant_count;
    if (POULSBACK_SELFCHECK)
        out->core = v->core;
}

/* HANDLE in the open frame's SUBMIT, once. */
static int frame_bo(struct poulsback_frame_writer *w, uint32_t handle)
{
    if (!handle)
        return POULSBACK_REFUSED(-EINVAL);
    if (handle == w->pds.handle || handle == w->vertices.handle || handle == w->indices.handle)
        return 0;
    uint16_t *slot = &w->extra_slot[handle % 16u];
    if (*slot < w->extra_count && w->extra[*slot] == handle)
        return 0;
    for (uint32_t i = w->extra_count; i--;)
        if (w->extra[i] == handle) {
            *slot = (uint16_t)i;
            return 0;
        }
    if (w->extra_count >= POULSBACK_FRAME_EXTRA_BOS && w->extra_count >= frame_extra_limit(w))
        return -ENOSPC;
    *slot = (uint16_t)w->extra_count;
    w->extra[w->extra_count++] = handle;
    return 0;
}
static uint32_t place_slot(uint64_t id)
{
    return (uint32_t)(id * UINT64_C(0x9e3779b97f4a7c15) >>
                      53); /* the top eleven bits: PLACE_HASH */
}
static const struct program_place *place_find(const struct poulsback_frame_writer *w, uint64_t id)
{
    for (uint32_t at = place_slot(id); w->place_hash[at]; at = (at + 1u) & (PLACE_HASH - 1u))
        if (w->place[w->place_hash[at] - 1u].id == id)
            return &w->place[w->place_hash[at] - 1u];
    return NULL;
}
/* Whether the programs fit from the current placement cursors; placed code stays. An empty batch
 * may recycle after waiting (poulsback_frame_programs_prepare). */
static bool code_room(const struct poulsback_frame_writer *w, const struct poulsback_frame_plan *s,
                      bool recycle)
{
    uint32_t places = recycle ? 0 : w->places;
    uint32_t chunk = recycle ? 0 : w->program_current;
    uint32_t used = recycle ? 0 : w->program_used;
    for (uint32_t i = 0; i < s->program_count; ++i) {
        const struct poulsback_frame_gpu_program *p = &s->program[i];
        if (!recycle && place_find(w, p->id))
            continue;
        if (!p->id || !p->instruction_count || p->instruction_count > PROGRAM_CHUNK / 8u ||
            places == PROGRAMS)
            return false;
        uint32_t bytes = p->instruction_count * 8u, at = align(used, 16);
        if (at + bytes > code_chunk_bytes(chunk, PROGRAM_CHUNK)) {
            ++chunk;
            at = 0;
            while (chunk < PROGRAM_CHUNKS && bytes > code_chunk_bytes(chunk, PROGRAM_CHUNK))
                ++chunk;
        }
        if (chunk == PROGRAM_CHUNKS)
            return false;
        ++places;
        used = at + bytes;
    }
    return true;
}
struct frame_limits {
    uint32_t stream, pds;
};
static struct frame_limits frame_limits(uint64_t pds_bytes, uint64_t vertex_bytes)
{
    const uint64_t pds =
        pds_bytes < POULSBACK_FRAME_PDS_BYTES ? pds_bytes : POULSBACK_FRAME_PDS_BYTES;
    const uint64_t floor = POULSBACK_FRAME_GPU_PDS + BACKGROUND_PDS_RESERVE;
    return (struct frame_limits){vertex_bytes < POULSBACK_FRAME_VERTEX_BYTES
                                     ? (uint32_t)vertex_bytes
                                     : POULSBACK_FRAME_VERTEX_BYTES,
                                 pds > floor ? (uint32_t)(pds - floor) : 0u};
}
/* A closed frame is measured as a frame slot's. */
static struct frame_limits open_limits(const struct poulsback_frame_writer *w)
{
    return w->open ? frame_limits(w->pds.size, w->vertices.size)
                   : frame_limits(POULSBACK_FRAME_PDS_BYTES, POULSBACK_FRAME_VERTEX_BYTES);
}
static bool space_room(const struct poulsback_frame_writer *w,
                       const struct poulsback_frame_space *s, struct poulsback_frame_plan *p,
                       struct frame_limits limit)
{
    uint32_t stream = w->open ? w->vertex_bytes : 0;
    uint32_t pds = w->open ? w->gpu_pds_bytes : 0;
    uint32_t bos = w->open ? w->extra_count : 0;
    /* the TA window: each item at its kind's charge, any other object at a frame object's */
    uint32_t window = (s->objects - s->item_count) * window_cpu_draw(w->core);
    for (uint32_t i = 0; i < s->item_count; ++i)
        window += s->items[i].gpu ? WINDOW_GPU_DRAW : window_cpu_draw(w->core);
    /* the words after the points before the list, which has no triangle after points of its own;
     * behind a single item they may pass the window's end */
    if (w->open && w->points && s->item_count > 1)
        window += 4u * w->core->after_points_words;
    if (window + (w->open ? w->window_bytes : 0) > TA_WINDOW || stream > limit.stream ||
        p->stream_bytes > limit.stream - stream || pds > limit.pds ||
        p->gpu_pds_bytes > limit.pds - pds || s->anonymous_bos > POULSBACK_FRAME_EXTRA_BOS)
        return false;
    for (uint32_t i = 0; i < p->bo_count; ++i) {
        bool found = p->bo[i] == w->indices.handle ||
                     (w->open && (p->bo[i] == w->pds.handle || p->bo[i] == w->vertices.handle));
        for (uint32_t k = w->open ? w->extra_count : 0; !found && k--;)
            found = p->bo[i] == w->extra[k];
        bos += !found;
    }
    /* the frame's first operation may recycle the chunks */
    const bool unprepared = !w->open || !w->prepared;
    bool recycle =
        unprepared && w->places &&
        (w->places > PROGRAMS - PROGRAM_RESERVE ||
         (w->program_current + 1u == PROGRAM_CHUNKS && w->program_used > PROGRAM_CHUNK / 2u));
    p->total_extra = bos + s->anonymous_bos;
    return (p->total_extra <= POULSBACK_FRAME_EXTRA_BOS ||
            (w->open && p->total_extra <= frame_extra_limit(w))) &&
           (code_room(w, p, recycle) || (unprepared && code_room(w, p, true)));
}
bool poulsback_frame_room(const struct poulsback_frame_writer *w,
                          const struct poulsback_frame_space *s)
{
    struct poulsback_frame_plan planned;
    return poulsback_frame_space_plan(w, s, &planned);
}
/* Places program ID, which has no place yet. */
static int program_place(struct poulsback_frame_writer *w, uint64_t id, const uint32_t *words,
                         uint32_t instructions)
{
    uint32_t bytes = instructions * 8u, at = align(w->program_used, 16);
    if (!instructions || bytes > PROGRAM_CHUNK)
        return POULSBACK_REFUSED(-E2BIG);
    if (w->places == PROGRAMS)
        return -ENOSPC;
    if (!w->program_chunks || at + bytes > code_chunk_bytes(w->program_current, PROGRAM_CHUNK)) {
        uint32_t next = w->program_chunks ? w->program_current + 1u : 0;
        while (next < PROGRAM_CHUNKS && bytes > code_chunk_bytes(next, PROGRAM_CHUNK))
            next++;
        if (next == PROGRAM_CHUNKS)
            return -ENOSPC;
        /* a chunk skipped as too small is made too */
        while (w->program_chunks <= next) {
            int ret = w->ops.alloc(w->ops.data, POULSBACK_BO_CLASS_CODE,
                                   code_chunk_bytes(w->program_chunks, PROGRAM_CHUNK),
                                   &w->program[w->program_chunks]);
            if (ret)
                return ret;
            w->program_chunks++;
        }
        w->program_current = next;
        at = 0;
    }
    uint32_t slot = place_slot(id);
    const struct poulsback_frame_bo *bo = &w->program[w->program_current];
    poulsback_frame_put(bo, at, words, bytes);
    if (w->core->first_word) {
        const uint32_t first = w->core->first_word(words, bo->gpu_va + at);
        poulsback_frame_put(bo, at, &first, sizeof(first));
    }
    w->place[w->places++] = (struct program_place){
        id, w->program_current, at, {w->core->use_link(bo, at, 0), w->core->use_link(bo, at, 1)}};
    while (w->place_hash[slot])
        slot = (slot + 1u) & (PLACE_HASH - 1u);
    w->place_hash[slot] = (uint16_t)w->places;
    w->program_used = at + bytes;
    return 0;
}
/* Program ID's address fields for a vertex or, with PIXEL 1, a pixel task; -ENOSPC when the draw's
 * preparation did not place it. */
static int program_link(const struct poulsback_frame_writer *w, uint64_t id, uint32_t pixel,
                        uint32_t *link)
{
    const struct program_place *p = place_find(w, id);
    if (!p)
        return -ENOSPC;
    *link = p->link[pixel];
    return *link != SGX_FRAME_NO_LINK ? 0 : POULSBACK_REFUSED(-EINVAL);
}
uint64_t poulsback_frame_program_at(const struct poulsback_frame_writer *w, uint32_t handle,
                                    uint64_t offset, uint32_t *instruction)
{
    const struct program_place *p = NULL;
    for (uint32_t i = 0; i < w->places; i++)
        if (w->program[w->place[i].chunk].handle == handle && w->place[i].offset <= offset &&
            (!p || w->place[i].offset > p->offset))
            p = &w->place[i];
    if (!p)
        return 0;
    *instruction = (uint32_t)(offset - p->offset) / 8u;
    return p->id;
}
/* The chunks emptied once the GPU is done with them. */
static int programs_recycle(struct poulsback_frame_writer *w)
{
    int ret = w->ops.idle(w->ops.data);
    if (!ret) {
        w->places = w->program_current = w->program_used = 0;
        memset(w->place_hash, 0, sizeof(w->place_hash));
    }
    return ret;
}
/* The plan's programs placed. Before a frame's first operation the chunks are emptied when its
 * draws could otherwise fill the places mid-frame. */
int poulsback_frame_programs_prepare(struct poulsback_frame_writer *w,
                                     const struct poulsback_frame_plan *s)
{
    const bool low =
        w->places > PROGRAMS - PROGRAM_RESERVE ||
        (w->program_current + 1u == PROGRAM_CHUNKS && w->program_used > PROGRAM_CHUNK / 2u);
    int e = !w->prepared && (low || !code_room(w, s, false)) ? programs_recycle(w) : 0;
    for (uint32_t i = 0; !e && i < s->program_count; ++i) {
        uint32_t emit[2u * SGX_FRAME_EMIT_INSTRUCTIONS];
        const struct poulsback_frame_gpu_program *p = &s->program[i];
        if (place_find(w, p->id))
            continue;
        const uint32_t *words = p->words;
        if (p->id == STATE_EMIT_ID) {
            w->core->emit_programs(emit);
            words = emit;
        }
        if (!words)
            return -EINVAL;
        e = program_place(w, p->id, words, p->instruction_count);
    }
    return e;
}
/* A PDS program starts on a 32-byte boundary, the PDS data cache line: each program EMGD runs
 * starts there (the TA's address fields count 16-byte units and would take 16).
 * poulsback_frame_space_plan charges each program its size rounded up to PDS_ALIGN, and only the
 * first start can lie off the line (by at most PDS_ALIGN - 4, as every size is a whole number of
 * words). */
#define PDS_ALIGN 32u
#define PDS_FIRST_START (PDS_ALIGN - 4u)
static inline uint32_t pds_charge(uint32_t bytes)
{
    return align(bytes, PDS_ALIGN);
}
/* COUNT words into the GPU-draw area of the frame's PDS buffer. */
static int gpu_pds(struct poulsback_frame_writer *w, const uint32_t *words, uint32_t count,
                   uint64_t *va)
{
    uint32_t at = POULSBACK_FRAME_GPU_PDS + align(w->gpu_pds_bytes, PDS_ALIGN);
    if (at > w->pds.size || count * 4u > w->pds.size - at)
        return -ENOSPC;
    memcpy(w->pds.map + at, words, count * 4u);
    w->gpu_pds_bytes = at + count * 4u - POULSBACK_FRAME_GPU_PDS;
    *va = w->pds.gpu_va + at;
    return 0;
}
int poulsback_frame_stream(struct poulsback_frame_writer *w, uint32_t bytes, uint32_t alignment,
                           void **cpu, uint64_t *address, uint32_t *handle)
{
    uint32_t at = align(w->vertex_bytes, alignment);
    if (!w->open || !bytes || !alignment || (alignment & (alignment - 1u)) ||
        at > w->vertices.size || bytes > w->vertices.size - at)
        return POULSBACK_REFUSED(-E2BIG);
    *cpu = w->vertices.map + at;
    *address = w->vertices.gpu_va + at;
    *handle = w->vertices.handle;
    w->vertex_bytes = at + bytes;
    return 0;
}
void poulsback_frame_sequence(const struct poulsback_frame_writer *w, uint64_t *address,
                              uint32_t *handle)
{
    *address = w->indices.gpu_va;
    *handle = w->indices.handle;
}

/* Copies COUNT CONSTANTS to the frame stream and writes the task behind them: its DMA brings them to
 * sa0, and its program has nothing to do but end. PIXEL 1 makes it a pixel task. */
static int secondary(struct poulsback_frame_writer *w, const uint32_t *constants, uint32_t count,
                     uint32_t pixel, struct sgx_frame_constants *at)
{
    uint32_t task[3] = {0};
    struct sgx535_vertex_secondary sec;
    uint64_t block_va;
    uint32_t handle;
    void *block;
    int ret;
    ret = program_link(w, NOP_END_ID, pixel, &task[0]);
    if (ret)
        return ret;
    if (sgx535_vertex_secondary_build(w->core->use, count, task, &sec) != SGX535_VERTEX_OK)
        return POULSBACK_REFUSED(-EINVAL);
    ret = poulsback_frame_stream(w, count * 4u, 16, &block, &block_va, &handle);
    if (ret)
        return ret;
    memcpy(block, constants, count * 4u);
    for (uint32_t t = 0; t < sec.transfer_count; t++)
        sec.words[sec.source_word[t]] = (uint32_t)(block_va + sec.source_offset[t]);
    at->data_words = sec.data_words;
    return gpu_pds(w, sec.words, sec.word_count, &at->pds);
}
/* ISP groups GROUPS (ISPA's bit set, BF-ISPC's highest) of WORDS into REC. */
static void isp_groups(struct sgx535_mte_state *rec, uint32_t groups, const uint32_t *words)
{
    for (unsigned g = SGX535_MTE_ISPA; g <= SGX535_MTE_BF_ISPC; g++)
        if (groups >> g & 1u)
            sgx535_mte_set(rec, (enum sgx535_mte_group)g, &words[g]);
}
/* The TA state record of REC's groups in MASK in the stream, the state task
 * that delivers it through the copy-and-emit program at EMIT_LINK, and ENTRY,
 * the STATE entry naming the task. */
static int state_task(struct poulsback_frame_writer *w, const struct sgx535_mte_state *rec,
                      uint32_t mask, uint32_t emit_link, uint32_t entry[2])
{
    uint32_t record[SGX535_MTE_STATE_WORDS], start[3], handle, count;
    struct sgx535_vertex_secondary task;
    uint64_t record_va, task_va;
    void *block;
    int ret;
    count = sgx535_mte_record(rec, mask, record);
    ret = count ? poulsback_frame_stream(w, count * 4u, 16, &block, &record_va, &handle)
                : POULSBACK_REFUSED(-EINVAL);
    if (ret)
        return ret;
    memcpy(block, record, count * 4u);
    w->core->vertex_task(emit_link + (count - 1u) * w->core->emit_step, 0, false, start);
    if (record_va > UINT32_MAX || count > SGX535_MTE_EMIT_COUNT ||
        sgx535_vertex_secondary_build(w->core->use, count, start, &task) != SGX535_VERTEX_OK)
        return POULSBACK_REFUSED(-EINVAL);
    task.words[task.source_word[0]] = (uint32_t)record_va;
    ret = gpu_pds(w, task.words, task.word_count, &task_va);
    if (ret)
        return ret;
    sgx_frame_state_entry(w->core, task_va, w->core->emit_step ? count : SGX535_MTE_EMIT_COUNT,
                          false, entry);
    return 0;
}
/* A CPU-shaded draw's own ISP words (a clear object): a record
 * of the ISP groups alone, after the group's STATE. */
int poulsback_frame_cpu_state(struct poulsback_frame_writer *w,
                              const struct poulsback_frame_vertices *in, struct draw *x)
{
    struct sgx535_mte_state rec = {0};
    uint32_t emit_link;
    int ret;
    if (in->isp_groups > 0x3fu || !(in->isp_groups & 1u) || !in->isp)
        return POULSBACK_REFUSED(-EINVAL);
    ret = program_link(w, STATE_EMIT_ID, 0, &emit_link);
    if (ret)
        return ret;
    isp_groups(&rec, in->isp_groups, in->isp);
    x->state.count = 1;
    return state_task(w, &rec, ~0u, emit_link, x->state.word);
}
/* What makes F's pixel state, as words (F has passed pixel_state's checks). */
static uint32_t memo_key(const struct poulsback_frame_fragment *f, const uint32_t *outputs,
                         uint32_t key[MEMO_KEY])
{
    static const uint32_t group_outputs[SGX_FRAME_OUTPUT_WORDS] = {0};
    const uint32_t *o = outputs ? outputs : group_outputs;
    const uint32_t head[11] = {(uint32_t)f->id,
                               (uint32_t)(f->id >> 32),
                               f->temps,
                               f->phase2,
                               f->primary,
                               f->iteration_count,
                               f->constant_count,
                               f->isp_groups,
                               o[SGX_FRAME_SELECTION],
                               o[SGX_FRAME_SIZES],
                               f->per_instance};
    uint32_t n = 11u + f->iteration_count, fourth = 0;
    memcpy(key, head, sizeof(head));
    memcpy(key + 11, f->iteration, f->iteration_count * 4u);
    memcpy(key + n, f->isp, 6u * 4u);
    n += 6u;
    if (f->constant_count)
        memcpy(key + n, f->constants, f->constant_count * 4u);
    n += f->constant_count;
    key[n++] = f->texture_mask;
    key[n++] = f->texture_bo_count;
    for (uint32_t i = 0; i < f->iteration_count; i++)
        if (f->texture_mask >> i & 1u) {
            memcpy(key + n, f->texture[i].word, 12);
            n += 3;
            fourth |= f->texture[i].word[3];
        }
    memcpy(key + n, f->texture_bo, f->texture_bo_count * 4u);
    n += f->texture_bo_count;
    key[n++] = f->has_viewport;
    if (f->has_viewport) {
        memcpy(key + n, f->viewport, sizeof(f->viewport));
        n += 6;
    }
    if (fourth) /* only where the core has one: the others' keys keep their places */
        for (uint32_t m = f->texture_mask; m; m &= m - 1u)
            key[n++] = f->texture[__builtin_ctz(m)].word[3];
    if (o[SGX_FRAME_CONTROL])
        key[n++] = o[SGX_FRAME_CONTROL];
    return n;
}
static bool plan_program(struct poulsback_frame_plan *s, uint64_t id, const uint32_t *words,
                         uint32_t count)
{
    for (uint32_t i = 0; i < s->program_count; ++i)
        if (s->program[i].id == id)
            return true;
    if (s->program_count == FRAME_PLAN_PROGRAMS)
        return false;
    s->program[s->program_count++] =
        (struct poulsback_frame_gpu_program){.id = id, .words = words, .instruction_count = count};
    return true;
}
static bool plan_bo(struct poulsback_frame_plan *s, uint32_t handle)
{
    if (!handle) /* not-yet-bound slot stream storage is already in SUBMIT */
        return true;
    for (uint32_t i = s->bo_count; i--;)
        if (s->bo[i] == handle)
            return true;
    if (s->bo_count == POULSBACK_FRAME_EXTRA_BOS)
        return false;
    s->bo[s->bo_count++] = handle;
    return true;
}
/* Whether F's record, with the draw's OUTPUTS when it has its own, holds more
 * than a state task emits: its ISP groups then go first in a record of their
 * own, as EMGD sends them (docs/hardware/3d.md#ta-state-records). No outputs: at
 * most 16 words, so a draw pixel_cached can answer for never splits. */
static bool record_split(const struct poulsback_frame_writer *w,
                         const struct poulsback_frame_fragment *f, bool outputs)
{
    const uint32_t words = 1u + (uint32_t)__builtin_popcount(f->isp_groups) +
                           sgx535_mte_group_size(SGX535_MTE_PDS) +
                           (f->has_viewport ? sgx535_mte_group_size(SGX535_MTE_VIEWPORT) : 0) +
                           (outputs ? (uint32_t)__builtin_popcount(w->core->output_groups) : 0);
    return words > SGX535_MTE_EMIT_COUNT;
}
static bool own_outputs(const struct sgx_frame_core *core, const struct poulsback_frame_gpu_draw *d)
{
    return (d->tc_count | d->points | d->clip_planes | (d->color & core->sends_colour)) ||
           (d->fragment && d->fragment->base);
}
static bool same_outputs(const uint32_t *a, const uint32_t *b)
{
    return !((a[0] ^ b[0]) | (a[1] ^ b[1]) | (a[2] ^ b[2]));
}
static uint32_t memo_slot(const uint32_t *key, uint32_t words)
{
    uint32_t h = words * 2654435761u;
    for (uint32_t i = 0; i < words; i++)
        h = (h * 16777619u) ^ key[i];
    return h & (PIXEL_STATES - 1u);
}
static const struct pixel_memo *memo_find(const struct poulsback_frame_writer *w,
                                          const uint32_t *key, uint32_t words, uint32_t *slot_out)
{
    uint32_t slot = memo_slot(key, words);
    if (slot_out)
        *slot_out = slot;
    const struct pixel_memo *m = &w->memo[slot];
    return w->memo_epoch && m->epoch == w->memo_epoch && m->words == words &&
                   !memcmp(m->key, key, words * 4u)
               ? m
               : NULL;
}
/* OWN: D has outputs of its own, and is charged as distinct. */
static bool pixel_cached(const struct poulsback_frame_writer *w,
                         const struct poulsback_frame_gpu_draw *d, bool own)
{
    if (!w->open || own)
        return false;
    const struct poulsback_frame_fragment *f = d->fragment;
    if (f == w->last_fragment && f->id == w->last_id && f->generation == w->last_generation &&
        !w->last_outputs_set)
        return true;
    uint32_t key[MEMO_KEY], words = memo_key(f, NULL, key);
    return memo_find(w, key, words, NULL) != NULL;
}
static uint32_t primary_pds_bytes(enum sgx_use_core core, const struct poulsback_frame_gpu_draw *d)
{
    uint32_t stride[SGX535_VERTEX_PDS_STRIDES], strides = 0;
    for (uint32_t i = 0; i < d->element_count; ++i) {
        uint32_t value = d->element[i].stride, k;
        if (!value)
            continue;
        for (k = 0; k < strides && stride[k] != value; ++k) {
        }
        if (k == strides) {
            if (strides == SGX535_VERTEX_PDS_STRIDES)
                return 0;
            stride[strides++] = value;
        }
    }
    /* vertex.c's data: each source and descriptor, then DOUTU0 and 1; the moving strides, then
     * DOUTU2 */
    const uint32_t d0 = sgx_pds_data(core, 0, 2u * d->element_count + 1u);
    const uint32_t d1 = sgx_pds_data(core, 1, strides);
    uint32_t data = ((d0 > d1 ? d0 : d1) + 4u) & ~3u;
    return 4u * (data + strides + d->element_count + 2u);
}
static bool space_plan(const struct poulsback_frame_writer *w,
                       const struct poulsback_frame_space *in, struct poulsback_frame_plan *s,
                       struct frame_limits limit)
{
    if (!in->objects || in->objects > POULSBACK_FRAME_MAX_DRAWS ||
        (in->item_count && (in->item_count != in->objects || !in->items)) ||
        in->stream_bytes > POULSBACK_FRAME_VERTEX_BYTES)
        return false;
    s->stream_bytes = in->stream_bytes;
    /* the first program's start may be off the line */
    s->gpu_pds_bytes = in->item_count ? PDS_FIRST_START : 0u;
    s->bo_count = s->program_count = 0;
    bool memo = true;
    for (uint32_t i = 0; i < in->item_count; ++i) {
        const struct poulsback_frame_prepare *item = &in->items[i];
        const struct poulsback_frame_gpu_draw *d = item->gpu;
        if (!item->shape)
            return false;
        if (!d) {
            if (!item->vertex_bytes || item->vertex_bytes > POULSBACK_FRAME_VERTEX_BYTES ||
                item->isp_groups > 0x3fu)
                return false;
            s->stream_bytes += item->vertex_bytes + 15u;
            if (item->isp_groups) {
                s->stream_bytes += 4u * (1u + (uint32_t)__builtin_popcount(item->isp_groups)) + 15u;
                s->gpu_pds_bytes += pds_charge(SGX535_MTE_TASK_WORDS * 4u);
                if (!plan_program(s, STATE_EMIT_ID, NULL, w->core->emit_instructions))
                    return false;
            }
        } else {
            if (!d->program || !d->element_count ||
                d->element_count > POULSBACK_FRAME_GPU_ELEMENTS || !d->constant_count ||
                d->constant_count > SGX535_VERTEX_CONSTANTS ||
                !plan_program(s, NOP_END_ID, w->core->end_program, w->core->end_instructions) ||
                !plan_program(s, d->program->id, d->program->words, d->program->instruction_count))
                return false;
            uint32_t primary = primary_pds_bytes(w->core->use, d);
            if (!primary)
                return false;
            s->stream_bytes += d->constant_count * 4u + 15u;
            s->gpu_pds_bytes +=
                pds_charge((d->constant_count <= 16u ? 15u : SGX535_VERTEX_SECONDARY_MAX_WORDS) *
                           4u) +
                pds_charge(primary);
            for (uint32_t k = 0; k < d->element_count; ++k)
                if (!plan_bo(s, d->element[k].handle))
                    return false;
            if (!plan_bo(s, d->index_handle))
                return false;
            if (d->texture_bo_count > POULSBACK_FRAME_VERTEX_TEXTURES)
                return false;
            for (uint32_t k = 0; k < d->texture_bo_count; ++k)
                if (!plan_bo(s, d->texture_bo[k]))
                    return false;
            const struct poulsback_frame_fragment *f = d->fragment;
            if (f) {
                if (f->iteration_count > POULSBACK_FRAME_FRAGMENT_ITERATIONS ||
                    sgx535_pixel_pds_outputs(f->iteration_count, f->texture_mask) >
                        SGX535_PIXEL_PDS_MAX_OUTPUTS ||
                    f->constant_count > 128u ||
                    f->texture_bo_count > POULSBACK_FRAME_FRAGMENT_TEXTURES)
                    return false;
                for (uint32_t k = 0; k < f->texture_bo_count; ++k)
                    if (!plan_bo(s, f->texture_bo[k]))
                        return false;
                const bool own = own_outputs(w->core, d);
                /* an item repeating the previous item's draw takes its pixel state again */
                bool cached =
                    (i && in->items[i - 1u].gpu == d) || (memo && pixel_cached(w, d, own));
                if (!cached) {
                    memo = false;
                    if (!plan_program(s, f->instruction_count ? f->id : NOP_END_ID,
                                      f->instruction_count ? f->words : w->core->end_program,
                                      f->instruction_count ? f->instruction_count
                                                           : w->core->end_instructions) ||
                        !plan_program(s, STATE_EMIT_ID, NULL, w->core->emit_instructions))
                        return false;
                    const uint32_t records = record_split(w, f, own) ? 2u : 1u;
                    s->stream_bytes += records * (SGX535_MTE_EMIT_COUNT * 4u + 15u);
                    s->gpu_pds_bytes += pds_charge(SGX535_PIXEL_PDS_MAX_WORDS * 4u) +
                                        records * pds_charge(SGX535_MTE_TASK_WORDS * 4u);
                    if (f->constant_count) {
                        s->stream_bytes += f->constant_count * 4u + 15u;
                        s->gpu_pds_bytes += pds_charge(SGX535_VERTEX_SECONDARY_MAX_WORDS * 4u);
                    }
                }
            }
        }
        if (s->stream_bytes > POULSBACK_FRAME_VERTEX_BYTES ||
            s->gpu_pds_bytes > POULSBACK_FRAME_PDS_BYTES - POULSBACK_FRAME_GPU_PDS)
            return false;
    }
    return space_room(w, in, s, limit);
}
int poulsback_frame_stream_miss(struct poulsback_frame_writer *w,
                                const struct poulsback_frame_space *in,
                                struct poulsback_frame_bo *slot, uint32_t *need)
{
    struct poulsback_frame_plan plan;
    *need = 0;
    if (slot->size >= POULSBACK_FRAME_VERTEX_BYTES ||
        !space_plan(w, in, &plan, frame_limits(w->pds.size, POULSBACK_FRAME_VERTEX_BYTES)) ||
        w->vertex_bytes + plan.stream_bytes <= slot->size)
        return POULSBACK_PREPARE_NO_FIT;
    *need = w->vertex_bytes + plan.stream_bytes;
    /* Once a draw has been prepared even an unwritten range can have a published address. */
    if (w->prepared || w->draw_count || w->vertex_bytes)
        return POULSBACK_PREPARE_NO_FIT;
    struct poulsback_frame_bo fresh;
    int ret = w->ops.alloc(w->ops.data, POULSBACK_BO_CLASS_GENERAL,
                           align(*need, POULSBACK_FRAME_STREAM_STEP), &fresh);
    if (ret)
        return ret;
    w->ops.free(w->ops.data, slot);
    w->vertices = *slot = fresh;
    return 0;
}
bool poulsback_frame_space_plan(const struct poulsback_frame_writer *w,
                                const struct poulsback_frame_space *in,
                                struct poulsback_frame_plan *s)
{
    return space_plan(w, in, s, open_limits(w));
}
bool poulsback_frame_space_quick(const struct poulsback_frame_writer *w,
                                 const struct poulsback_frame_space *in, uint32_t *stream_bytes,
                                 uint32_t *gpu_pds_bytes)
{
    if (!w->open || !w->draw_count || in->objects != 1 || in->item_count != 1 || !in->items ||
        !in->items->shape || !in->items->gpu)
        return false;
    const struct poulsback_frame_gpu_draw *d = in->items->gpu;
    const struct poulsback_frame_fragment *f = d->fragment;
    if (!d->program || !d->element_count || d->element_count > POULSBACK_FRAME_GPU_ELEMENTS ||
        !d->constant_count || d->constant_count > SGX535_VERTEX_CONSTANTS ||
        d->texture_bo_count > POULSBACK_FRAME_VERTEX_TEXTURES ||
        (f &&
         (f->iteration_count > POULSBACK_FRAME_FRAGMENT_ITERATIONS ||
          sgx535_pixel_pds_outputs(f->iteration_count, f->texture_mask) >
              SGX535_PIXEL_PDS_MAX_OUTPUTS ||
          f->constant_count > 128u || f->texture_bo_count > POULSBACK_FRAME_FRAGMENT_TEXTURES)))
        return false;
    const uint32_t primary = primary_pds_bytes(w->core->use, d);
    if (!primary || in->stream_bytes > POULSBACK_FRAME_VERTEX_BYTES)
        return false;
    /* space_plan's charges with a new pixel state of two records, every BO new to the frame */
    uint32_t stream = in->stream_bytes + d->constant_count * 4u + 15u;
    uint32_t pds =
        PDS_FIRST_START + pds_charge(primary) + pds_charge(SGX535_VERTEX_SECONDARY_MAX_WORDS * 4u);
    uint32_t bos = in->anonymous_bos + d->element_count + 1u + d->texture_bo_count;
    if (f) {
        stream += 2u * (SGX535_MTE_EMIT_COUNT * 4u + 15u) + f->constant_count * 4u + 15u;
        pds += pds_charge(SGX535_PIXEL_PDS_MAX_WORDS * 4u) +
               2u * pds_charge(SGX535_MTE_TASK_WORDS * 4u) +
               pds_charge(SGX535_VERTEX_SECONDARY_MAX_WORDS * 4u);
        bos += f->texture_bo_count;
    }
    const struct frame_limits limit = open_limits(w);
    *stream_bytes = stream, *gpu_pds_bytes = pds;
    return w->window_bytes + WINDOW_GPU_DRAW <= TA_WINDOW &&
           w->vertex_bytes + stream <= limit.stream && w->gpu_pds_bytes + pds <= limit.pds &&
           (w->extra_count + bos <= POULSBACK_FRAME_EXTRA_BOS ||
            w->extra_count + bos <= frame_extra_limit(w)) &&
           place_find(w, NOP_END_ID) && place_find(w, d->program->id) &&
           (!f ||
            (place_find(w, STATE_EMIT_ID) && (!f->instruction_count || place_find(w, f->id))));
}
bool poulsback_frame_quick_agrees(const struct poulsback_frame_writer *w,
                                  const struct poulsback_frame_plan *planned, uint32_t stream_bytes,
                                  uint32_t gpu_pds_bytes)
{
    for (uint32_t i = 0; i < planned->program_count; i++)
        if (!place_find(w, planned->program[i].id))
            return false;
    return planned->stream_bytes <= stream_bytes && planned->gpu_pds_bytes <= gpu_pds_bytes;
}
bool poulsback_frame_room_in(const struct poulsback_frame_writer *w,
                             const struct poulsback_frame_space *s, uint64_t pds_bytes,
                             uint64_t vertex_bytes)
{
    struct poulsback_frame_plan planned;
    return !w->open && space_plan(w, s, &planned, frame_limits(pds_bytes, vertex_bytes));
}
static void remember(struct poulsback_frame_writer *w, const struct poulsback_frame_fragment *f,
                     const uint32_t *outputs, const struct draw *x)
{
    w->last_fragment = f;
    w->last_id = f->id;
    w->last_generation = f->generation;
    w->last_outputs_set = outputs != NULL;
    if (outputs)
        memcpy(w->last_outputs, outputs, sizeof(w->last_outputs));
    w->last_state = x->state;
}
/* A backend program's per-draw pixel state: its USE code, its pixel PDS program, the SECONDARY
 * program and block, and the TA state record of the pds group naming them, delivered by a state
 * task; STATE is the TA STATE entry that follows the group's. OUTPUTS: the draw's output selects
 * and texture-coordinate sizes when they are not the group's. */
static int pixel_state(struct poulsback_frame_writer *w, const struct poulsback_frame_fragment *f,
                       const uint32_t *outputs, struct draw *x)
{
    static const uint32_t texfloat = 0;
    struct sgx535_pixel_pds_request r;
    struct sgx535_pixel_pds pds;
    struct sgx535_mte_state rec = {0};
    struct sgx_frame_constants constants;
    uint32_t link, emit_link, group[3], key[MEMO_KEY], words;
    uint64_t pds_va;
    int ret;
    if (!f->id || f->id >= STATE_EMIT_ID || f->per_instance > 1u ||
        (f->per_instance && !f->instruction_count) ||
        (f->instruction_count ? !f->words : f->iteration_count || f->constant_count) ||
        f->iteration_count > POULSBACK_FRAME_FRAGMENT_ITERATIONS ||
        sgx535_pixel_pds_outputs(f->iteration_count, f->texture_mask) >
            SGX535_PIXEL_PDS_MAX_OUTPUTS ||
        (f->constant_count && !f->constants) || f->constant_count > 128u || f->isp_groups > 0x3fu ||
        (f->isp_groups && !(f->isp_groups & 1u)) || f->texture_mask >> f->iteration_count ||
        f->texture_bo_count > POULSBACK_FRAME_FRAGMENT_TEXTURES)
        return POULSBACK_REFUSED(-EINVAL);
    if (f == w->last_fragment && f->id == w->last_id && f->generation == w->last_generation &&
        (outputs ? w->last_outputs_set && same_outputs(outputs, w->last_outputs)
                 : !w->last_outputs_set)) {
        x->state = w->last_state;
        return 0;
    }
    uint32_t slot = 0;
    words = memo_key(f, outputs, key);
    const struct pixel_memo *hit = memo_find(w, key, words, &slot);
    if (hit) {
        x->state = hit->state;
        remember(w, f, outputs, x);
        return 0;
    }
    if (w->core->pixel_inputs && !w->core->pixel_inputs(f->iteration, f->iteration_count, outputs))
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    /* no pixel program: the PDS's DOUTU names nop.end */
    ret = program_link(w, f->instruction_count ? f->id : NOP_END_ID, 1, &link);
    if (!ret)
        ret = program_link(w, STATE_EMIT_ID, 0, &emit_link);
    for (uint32_t i = 0; i < f->texture_bo_count && !ret; i++)
        ret = frame_bo(w, f->texture_bo[i]);
    if (ret)
        return ret;
    r = (struct sgx535_pixel_pds_request){link, f->temps,        f->phase2, f->iteration_count,
                                          {0},  f->texture_mask, {{{0}}},   f->per_instance};
    memcpy(r.iteration, f->iteration, f->iteration_count * 4u);
    memcpy(r.texture, f->texture, sizeof(r.texture));
    if (!w->core->pixel_pds(&r, &pds) ||
        !w->core->pixel_word(f->primary, f->temps, f->constant_count, &group[1]))
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    ret = gpu_pds(w, pds.words, pds.word_count, &pds_va);
    if (ret)
        return ret;
    /* the pds group holds 24 bits of 16-byte units above SGX535_FRAME_PDS_EXEC_BASE */
    if (pds_va < SGX535_FRAME_PDS_EXEC_BASE || pds_va - SGX535_FRAME_PDS_EXEC_BASE >= UINT64_C(1)
                                                                                          << 28)
        return POULSBACK_REFUSED(-EINVAL);
    group[0] = w->fs->words.no_constants;
    group[2] = sgx535_frame_pds_word(pds_va, pds.data_words);
    if (f->constant_count) {
        ret = secondary(w, f->constants, f->constant_count, 1, &constants);
        if (ret)
            return ret;
        group[0] = sgx535_frame_pds_word(constants.pds, constants.data_words);
    }
    /* the record: the draw's ISP groups, the pds group, its viewport, its
     * outputs (F32 texture coordinates: TEXFLOAT 0) */
    isp_groups(&rec, f->isp_groups, f->isp);
    sgx535_mte_set(&rec, SGX535_MTE_PDS, group);
    if (f->has_viewport)
        sgx535_mte_set(&rec, SGX535_MTE_VIEWPORT, f->viewport);
    if (outputs) {
        sgx535_mte_set(&rec, SGX535_MTE_OUTSELECTS, &outputs[SGX_FRAME_SELECTION]);
        if (w->core->output_groups >> SGX535_MTE_MTECTRL & 1u)
            sgx535_mte_set(&rec, SGX535_MTE_MTECTRL, &outputs[SGX_FRAME_CONTROL]);
        sgx535_mte_set(&rec, SGX535_MTE_TEXSIZE, &outputs[SGX_FRAME_SIZES]);
        sgx535_mte_set(&rec, SGX535_MTE_TEXFLOAT, &texfloat);
    }
    const bool split = record_split(w, f, outputs != NULL);
    x->state.count = split ? 2u : 1u;
    x->state.groups = (uint16_t)rec.present;
    ret = state_task(w, &rec, split ? f->isp_groups : ~0u, emit_link, x->state.word);
    if (!ret && split)
        ret = state_task(w, &rec, ~f->isp_groups, emit_link, x->state.word + 2);
    if (!ret) {
        struct pixel_memo *m = &w->memo[slot];
        if (!w->memo_epoch)
            w->memo_epoch = 1;
        m->epoch = w->memo_epoch;
        memcpy(m->key, key, words * 4u);
        m->words = words;
        m->state = x->state;
        remember(w, f, outputs, x);
    }
    return ret;
}

/* What X need not send of its state after LAST: the core has the group's state and over it LAST's
 * own. */
static uint8_t state_kept(const struct draw *last, const struct draw *x)
{
    if (last->g != x->g)
        return 0;
    if (last->pixel == x->pixel &&
        (!x->pixel || (last->state.count == x->state.count &&
                       !memcmp(last->state.word, x->state.word, own_state_bytes(x)))))
        return KEPT_STATE;
    const uint32_t changed = last->pixel ? last->state.groups : 0u;
    return changed & ~(x->pixel ? x->state.groups : 0u) ? 0 : KEPT_KIND;
}

static int draw_gpu(struct poulsback_frame_writer *w, const struct poulsback_frame_shape *s,
                    const struct poulsback_frame_gpu_draw *d)
{
    struct sgx535_frame_vertex_task v = {.outputs = d->color ? 8u : 4u};
    uint32_t outputs[SGX_FRAME_OUTPUT_WORDS];
    struct sgx535_vertex_pds_layout layout = {d->element_count, {{0}}, {0}};
    struct sgx535_vertex_pds *vpds;
    struct group *g;
    struct draw *x;
    uint32_t link;
    int ret;
    if (!d->program || !d->program->id || !d->count ||
        (!d->points && d->count % (d->lines   ? 2u
                                   : d->edges ? 4u
                                              : 3u)) ||
        d->points + d->lines + d->edges > 1 || (d->edges && d->index32) || d->count > 0x3fffffu ||
        !d->element_count || d->element_count > POULSBACK_FRAME_GPU_ELEMENTS || !d->constants ||
        !d->constant_count || d->constant_count > SGX535_VERTEX_CONSTANTS ||
        d->index_address > UINT32_MAX || (d->index_address & (d->index32 ? 3u : 1u)) ||
        (d->tc_count && !d->fragment) || d->tc_count > POULSBACK_FRAME_TCS || d->clip_planes > 8u ||
        (d->clip_planes && !d->fragment) || d->texture_bo_count > POULSBACK_FRAME_VERTEX_TEXTURES ||
        (d->program->samplers && !d->texture_bo_count))
        return POULSBACK_REFUSED(-EINVAL);
    /* Each DMA starts at a whole vec4 slot. Its reserved PA extent also
     * determines the input allocation and ATTRIBSIZE. */
    for (uint32_t e = 0; e < d->element_count; e++) {
        const struct poulsback_frame_gpu_element *a = &d->element[e];
        if (!a->dwords || a->dwords > 16u)
            return POULSBACK_REFUSED(-EINVAL);
        layout.element[e] = (struct sgx535_vertex_pds_element){v.inputs, a->dwords, a->stride};
        v.inputs += (a->dwords + 3u) & ~3u;
    }
    if (v.inputs > SGX535_VERTEX_ATTRIBUTES)
        return POULSBACK_REFUSED(-EINVAL);
    const bool own = own_outputs(w->core, d);
    if (own) {
        v.outputs = w->core->outputs(s, d, outputs);
        if (!v.outputs)
            return POULSBACK_REFUSED(-EINVAL);
    }
    v.temps = d->program->temps;
    if (!s->width || !s->height || s->width > 2048 || s->height > 2048 ||
        d->color != (s->shade != POULSBACK_FRAME_SOLID) ||
        d->flat != (s->shade == POULSBACK_FRAME_FLAT))
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    if (w->window_bytes > TA_WINDOW - WINDOW_GPU_DRAW)
        return -ENOSPC;
    g = poulsback_frame_resolved(w, s);
    if (!g)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    ret = program_link(w, d->program->id, 0, &link);
    if (ret)
        return ret;
    for (uint32_t e = 0; e < d->element_count; e++) {
        const struct poulsback_frame_gpu_element *a = &d->element[e];
        ret = frame_bo(w, a->handle);
        if (ret)
            return ret;
    }
    /* The vertex program samples in the TA phase, so its TA waits for the rasters ahead (SUBMIT
     * without TA_NO_TEXTURES, set with the draw below). */
    for (uint32_t k = 0; k < d->texture_bo_count; k++) {
        ret = frame_bo(w, d->texture_bo[k]);
        if (ret)
            return ret;
    }
    w->core->vertex_task(link, d->program->temps, d->program->per_instance, layout.task);
    {
        /* the layout's program, whose words take this draw's addresses */
        const uint32_t vidx =
            (layout.task[0] ^ layout.element_count ^ layout.element[0].stride) & (VPDS_MEMOS - 1u);
        vpds = &w->vpds_memo[vidx].vpds;
        if (!w->vpds_memo[vidx].valid ||
            memcmp(&w->vpds_memo[vidx].layout, &layout, sizeof(layout))) {
            if (sgx535_vertex_pds_build(w->core->use, &layout, vpds) != SGX535_VERTEX_OK)
                return POULSBACK_REFUSED(-EOPNOTSUPP);
            w->vpds_memo[vidx].valid = true;
            w->vpds_memo[vidx].layout = layout;
        }
    }
    for (uint32_t e = 0; e < d->element_count; e++)
        vpds->words[vpds->source_word[e]] = (uint32_t)d->element[e].address;
    /* whether the constants are not the last draw's, which the frame still holds */
    const bool fresh = !d->constants_serial || d->constants_serial != w->secondary.serial ||
                       d->program->id != w->secondary.program;
    if (fresh) {
        w->secondary.serial = 0;
        ret = secondary(w, d->constants, d->constant_count, 0, &w->secondary.at);
    }
    if (!ret)
        ret = gpu_pds(w, vpds->words, vpds->word_count, &v.pds);
    if (!ret)
        ret = frame_bo(w, d->index_handle);
    if (!ret && d->fragment)
        ret = pixel_state(w, d->fragment, own ? outputs : NULL, &w->draws[w->draw_count]);
    if (ret)
        return ret;
    v.data_words = vpds->data_words;
    x = &w->draws[w->draw_count];
    x->g = g;
    x->pixel = d->fragment != NULL;
    x->kept = 0;
    const struct sgx_frame_constants *constants = &w->secondary.at;
    if (w->core->keeps_draw) {
        if (w->points && !d->points) {
            x->kept = AFTER_POINTS;
            w->after_points_bytes += 4u * w->core->after_points_words;
            w->window_bytes += 4u * w->core->after_points_words;
        } else if (w->draw_count && x[-1].gpu) {
            x->kept = state_kept(x - 1, x);
            constants = fresh ? constants : NULL;
        }
        w->points = d->points;
    }
    x->tail_words = w->core->gpu_draw(d, &v, constants, x->tail);
    if (d->program->per_instance) {
        const uint32_t *list = x->tail + x->tail_words - SGX535_FRAME_LIST_WORDS;
        POULSBACK_TRACE("vs: per-instance program %llu task %08x,%08x,%08x primary %u temps %u "
                        "output %u input-bound %u output-partition %u\n",
                        (unsigned long long)d->program->id, layout.task[0], layout.task[1],
                        layout.task[2], v.inputs, v.temps, v.outputs, (list[2] >> 28) + 1u,
                        (list[3] >> 28) + 1u);
    }
    x->offset = x->count = 0;
    x->gpu = true;
    if (POULSBACK_SELFCHECK && !within_plan(w, 0))
        return POULSBACK_REFUSED(-EPROTO);
    if (fresh)
        w->secondary.program = d->program->id, w->secondary.serial = d->constants_serial;
    w->window_bytes += draw_ta_bytes(w->core, x);
    w->draw_count++;
    w->ta_samples |= d->texture_bo_count != 0;
    use_draw(w, !d->fragment || sgx535_isp_uses_zs(d->fragment->isp, d->fragment->isp_groups),
             !d->fragment || sgx535_isp_writes_zs(d->fragment->isp, d->fragment->isp_groups),
             d->fragment && d->fragment->has_viewport ? d->cover : NULL);
    return 0;
}
int poulsback_frame_draw_gpu(struct poulsback_frame_writer *w,
                             const struct poulsback_frame_shape *s,
                             const struct poulsback_frame_gpu_draw *d)
{
    uint32_t extra = w->extra_count, gpu = w->gpu_pds_bytes, stream = w->vertex_bytes;
    int ret;
    if (!w->open || !s || !d)
        return POULSBACK_REFUSED(-EINVAL);
    ret = draw_gpu(w, s, d);
    if (ret) {
        w->extra_count = extra;
        w->gpu_pds_bytes = gpu;
        w->vertex_bytes = stream;
    } else {
        w->sampled = d->sample && w->draw_count == 1;
        if (w->sampled)
            w->sample = *d->sample;
    }
    /* a full PDS area, BO list or code chunks refuse the draw; the frame stays as it was */
    return ret == -ENOSPC ? POULSBACK_REFUSED(-EOPNOTSUPP) : ret;
}

/* Two faces, or a draw behind the object that counts for it. Both are already prepared in one
 * reservation. A refusal of the first (-EOPNOTSUPP) leaves the frame as it was. The second differs
 * only in its object and its pixel state, so it alone is refused only for pixel state past the
 * writer's limits or that reads an output the draw does not name. Mesa's is neither: the compiler
 * keeps the same limits, and the outputs come from the same shader's inputs. As the first would
 * stay in the frame, the caller then stops the context, which submits no frame any more. */
int poulsback_frame_draw_gpu_pair(struct poulsback_frame_writer *w,
                                  const struct poulsback_frame_shape *const shape[2],
                                  const struct poulsback_frame_gpu_draw draw[2])
{
    if (!w || !w->open || !w->prepared || !shape || !shape[0] || !shape[1] || !draw)
        return POULSBACK_REFUSED(-EINVAL);
    unsigned matched = 0;
    for (uint32_t i = 0; i < w->resolved_count; ++i)
        if (w->resolved[i].shape == shape[matched] && ++matched == 2)
            break;
    if (matched != 2)
        return POULSBACK_REFUSED(-EINVAL);
    int e = poulsback_frame_draw_gpu(w, shape[0], &draw[0]);
    if (!e && (e = draw_gpu(w, shape[1], &draw[1])))
        e = e == -EOPNOTSUPP || e == -ENOSPC ? POULSBACK_REFUSED(-EPROTO) : e;
    w->last_fragment = NULL; /* pair fragments are draw-owned snapshots */
    return e;
}

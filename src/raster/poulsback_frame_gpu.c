// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The frame writer's GPU side (poulsback_frame.h). */
#include "poulsback_frame_private.h"
#include "poulsback_refuse.h"
#include "sgx535_isp_words.h"
#include "sgx535_pds_use_link.h"
#include "sgx535_pixel_pds.h"
#include "sgx535_use_code_bank.h"
#include "sgx535_vertex.h"
#include "sgx535_fs.h"
#include <errno.h>
#include <stdlib.h>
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
    if (w->extra_count == POULSBACK_FRAME_EXTRA_BOS)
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
 * may recycle after waiting, as programs() does. */
static bool code_room(const struct poulsback_frame_writer *w, const struct poulsback_frame_space *s,
                      bool recycle)
{
    uint32_t places = recycle ? 0 : w->places;
    uint32_t chunk = recycle ? 0 : w->program_current;
    uint32_t used = recycle ? 0 : w->program_used;
    for (uint32_t i = 0; i < s->program_count; ++i) {
        const struct poulsback_frame_gpu_program *p = &s->program[i];
        bool found = !recycle && place_find(w, p->id);
        for (uint32_t k = 0; k < i; ++k)
            found |= s->program[k].id == p->id;
        if (found)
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
                       const struct poulsback_frame_space *s, struct frame_limits limit)
{
    uint32_t draws = w->open ? w->draw_count : 0;
    uint32_t stream = w->open ? w->vertex_bytes : 0;
    uint32_t pds = w->open ? w->gpu_pds_bytes : 0;
    uint32_t bos = w->open ? w->extra_count : 0;
    /* the TA window: each item at its kind's charge, any other object at a frame object's */
    uint32_t window = (s->objects - s->item_count) * WINDOW_CPU_DRAW;
    for (uint32_t i = 0; i < s->item_count; ++i)
        window += s->items[i].gpu ? WINDOW_GPU_DRAW : WINDOW_CPU_DRAW;
    if (!s->objects || s->objects > POULSBACK_FRAME_MAX_DRAWS ||
        window > TA_WINDOW - (w->open ? w->window_bytes : 0) || stream > limit.stream ||
        s->stream_bytes > limit.stream - stream || pds > limit.pds ||
        s->gpu_pds_bytes > limit.pds - pds || s->bo_count > POULSBACK_FRAME_EXTRA_BOS ||
        s->anonymous_bos > POULSBACK_FRAME_EXTRA_BOS ||
        s->program_count > POULSBACK_FRAME_SPACE_PROGRAMS)
        return false;
    for (uint32_t i = 0; i < s->bo_count; ++i) {
        bool found = s->bo[i] == w->indices.handle ||
                     (w->open && (s->bo[i] == w->pds.handle || s->bo[i] == w->vertices.handle));
        if (!s->bo[i])
            return false;
        for (uint32_t k = w->open ? w->extra_count : 0; !found && k--;)
            if (s->bo[i] == w->extra[k]) {
                found = true;
                break;
            }
        for (uint32_t k = 0; !found && k < i; ++k)
            if (s->bo[i] == s->bo[k]) {
                found = true;
                break;
            }
        bos += !found;
    }
    const bool prepared = w->open && w->prepared;
    bool recycle =
        !draws && !prepared && w->places &&
        (w->places > PROGRAMS - PROGRAM_RESERVE ||
         (w->program_current + 1u == PROGRAM_CHUNKS && w->program_used > PROGRAM_CHUNK / 2u));
    return bos + s->anonymous_bos <= POULSBACK_FRAME_EXTRA_BOS &&
           (code_room(w, s, recycle) || (!draws && !prepared && code_room(w, s, true)));
}
bool poulsback_frame_room(const struct poulsback_frame_writer *w,
                          const struct poulsback_frame_space *s)
{
    struct poulsback_frame_space planned;
    return poulsback_frame_space_plan(w, s, &planned);
}
/* Program ID's DOUTU0 address fields, placing it first if needed. */
static int program_place(struct poulsback_frame_writer *w, uint64_t id, const uint32_t *words,
                         uint32_t instructions, uint32_t data_master, uint32_t *link, bool reserve)
{
    const struct program_place *p = place_find(w, id);
    struct sgx535_use_code_bank_input code;
    struct sgx535_pds_use_link_projection l;
    const struct poulsback_frame_bo *bo;
    if (!p) {
        if (w->prepared && !reserve)
            return -ENOSPC;
        uint32_t bytes = instructions * 8u, at = align(w->program_used, 16);
        if (!instructions || bytes > PROGRAM_CHUNK)
            return POULSBACK_REFUSED(-E2BIG);
        if (w->places == PROGRAMS)
            return -ENOSPC;
        if (!w->program_chunks ||
            at + bytes > code_chunk_bytes(w->program_current, PROGRAM_CHUNK)) {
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
        poulsback_frame_put(&w->program[w->program_current], at, words, bytes);
        struct program_place *add = &w->place[w->places++];
        uint32_t slot = place_slot(id);
        *add = (struct program_place){id, w->program_current, at};
        while (w->place_hash[slot])
            slot = (slot + 1u) & (PLACE_HASH - 1u);
        w->place_hash[slot] = (uint16_t)w->places;
        p = add;
        w->program_used = at + bytes;
    }
    bo = &w->program[p->chunk];
    code = (struct sgx535_use_code_bank_input){(uint32_t)bo->gpu_va, (uint32_t)bo->size,
                                               (uint32_t)(bo->gpu_va + p->offset),
                                               code_bank(bo->gpu_va, data_master), data_master};
    if (sgx535_pds_use_link_project(&code, &l) != SGX535_PDS_USE_LINK_OK)
        return POULSBACK_REFUSED(-EINVAL);
    *link = l.address_fields;
    return 0;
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
/* At a frame's first draw: room for each of its draws to place new vertex and pixel programs, which
 * would otherwise fill the places mid-frame, else the chunks emptied first. */
static int programs_room(struct poulsback_frame_writer *w)
{
    bool low = w->places > PROGRAMS - PROGRAM_RESERVE ||
               (w->program_current + 1u == PROGRAM_CHUNKS && w->program_used > PROGRAM_CHUNK / 2u);
    return !w->prepared && !w->draw_count && w->places && low ? programs_recycle(w) : 0;
}
int poulsback_frame_programs_prepare(struct poulsback_frame_writer *w,
                                     const struct poulsback_frame_space *s)
{
    const bool low =
        w->places > PROGRAMS - PROGRAM_RESERVE ||
        (w->program_current + 1u == PROGRAM_CHUNKS && w->program_used > PROGRAM_CHUNK / 2u);
    int e = !w->draw_count && !w->prepared && (low || !code_room(w, s, false)) ? programs_recycle(w)
                                                                               : 0;
    for (uint32_t i = 0; !e && i < s->program_count; ++i) {
        uint32_t unused, emit[4];
        const struct poulsback_frame_gpu_program *p = &s->program[i];
        if (place_find(w, p->id))
            continue;
        const uint32_t *words = p->words;
        if (!words && p->id == STATE_EMIT_ID &&
            sgx535_mte_emit_program(SGX535_MTE_EMIT_COUNT, emit))
            words = emit;
        if (!words)
            return -EINVAL;
        e = program_place(w, p->id, words, p->instruction_count, 0, &unused, true);
    }
    return e;
}
/* The SECONDARY task's nop.end and PROGRAM; once per frame without draws, a
 * full set of chunks is emptied after the GPU is done with them. */
static int programs(struct poulsback_frame_writer *w,
                    const struct poulsback_frame_gpu_program *program, uint32_t *nop,
                    uint32_t *link)
{
    static const uint32_t nop_end[2] = {SGX535_VERTEX_NOP_END_LOW, SGX535_VERTEX_NOP_END_HIGH};
    int ret = programs_room(w);
    for (int attempt = 0; !ret && attempt < 2; attempt++) {
        ret = program_place(w, NOP_END_ID, nop_end, 1, 0, nop, false);
        if (!ret)
            ret = program_place(w, program->id, program->words, program->instruction_count, 0, link,
                                false);
        if (ret != -ENOSPC || attempt || w->draw_count || w->prepared)
            break;
        ret = programs_recycle(w);
    }
    return ret;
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

/* A PDS program's address and data size as a TA pds group word. */
static uint32_t pds_word(uint64_t va, uint32_t data_words)
{
    return (uint32_t)((va - PDS_EXEC_BASE) >> 4 & 0xffffffu) | data_words / 4u << 26;
}
/* COUNT CONSTANTS into the frame stream and the SECONDARY PDS program that DMAs them into sa0 and
 * runs NOP (a nop.end task word): its address and data words. */
static int secondary(struct poulsback_frame_writer *w, const uint32_t *constants, uint32_t count,
                     uint32_t nop, uint64_t *va, uint32_t *data_words)
{
    const uint32_t task[3] = {nop, 0, 0};
    struct sgx535_vertex_secondary sec;
    uint64_t block_va;
    uint32_t handle;
    void *block;
    int ret;
    if (sgx535_vertex_secondary_build(count, task, &sec) != SGX535_VERTEX_OK)
        return POULSBACK_REFUSED(-EINVAL);
    ret = poulsback_frame_stream(w, count * 4u, 16, &block, &block_va, &handle);
    if (ret)
        return ret;
    memcpy(block, constants, count * 4u);
    for (uint32_t t = 0; t < sec.transfer_count; t++)
        sec.words[sec.source_word[t]] = (uint32_t)(block_va + sec.source_offset[t]);
    *data_words = sec.data_words;
    return gpu_pds(w, sec.words, sec.word_count, va);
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
    uint32_t record[SGX535_MTE_STATE_WORDS], task[SGX535_MTE_TASK_WORDS], handle, count;
    uint64_t record_va, task_va;
    void *block;
    int ret;
    count = sgx535_mte_record(rec, mask, record);
    ret = count ? poulsback_frame_stream(w, count * 4u, 16, &block, &record_va, &handle)
                : POULSBACK_REFUSED(-EINVAL);
    if (ret)
        return ret;
    memcpy(block, record, count * 4u);
    if (record_va > UINT32_MAX || !sgx535_mte_task((uint32_t)record_va, count, emit_link, task))
        return POULSBACK_REFUSED(-EINVAL);
    ret = gpu_pds(w, task, SGX535_MTE_TASK_WORDS, &task_va);
    if (ret)
        return ret;
    entry[0] = 0x40000000u | (uint32_t)(task_va >> 4);
    entry[1] = SGX535_MTE_STATE_W1;
    return 0;
}
/* A CPU-shaded draw's own ISP words (a clear object): a record
 * of the ISP groups alone, after the group's STATE. */
int poulsback_frame_cpu_state(struct poulsback_frame_writer *w,
                              const struct poulsback_frame_vertices *in, struct draw *x)
{
    struct sgx535_mte_state rec = {0};
    uint32_t emit[4], emit_link;
    int ret;
    if (in->isp_groups > 0x3fu || !(in->isp_groups & 1u) || !in->isp ||
        !sgx535_mte_emit_program(SGX535_MTE_EMIT_COUNT, emit))
        return POULSBACK_REFUSED(-EINVAL);
    ret = programs_room(w);
    if (!ret)
        ret = program_place(w, STATE_EMIT_ID, emit, 2, 0, &emit_link, false);
    if (ret)
        return ret;
    isp_groups(&rec, in->isp_groups, in->isp);
    x->state.count = 1;
    return state_task(w, &rec, ~0u, emit_link, x->state.word);
}
/* What makes F's pixel state, as words (F has passed pixel_state's checks). */
static uint32_t memo_key(const struct poulsback_frame_fragment *f, const uint32_t outputs[2],
                         uint32_t key[MEMO_KEY])
{
    static const uint32_t group_outputs[2] = {0, 0};
    const uint32_t *o = outputs ? outputs : group_outputs;
    const uint32_t head[11] = {
        (uint32_t)f->id,    (uint32_t)(f->id >> 32), f->temps,      f->phase2, f->primary,
        f->iteration_count, f->constant_count,       f->isp_groups, o[0],      o[1],
        f->per_instance};
    uint32_t n = 11u + f->iteration_count;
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
            memcpy(key + n, f->texture[i], 12);
            n += 3;
        }
    memcpy(key + n, f->texture_bo, f->texture_bo_count * 4u);
    n += f->texture_bo_count;
    key[n++] = f->has_viewport;
    if (f->has_viewport) {
        memcpy(key + n, f->viewport, sizeof(f->viewport));
        n += 6;
    }
    return n;
}
static bool space_program(struct poulsback_frame_space *s, uint64_t id, const uint32_t *words,
                          uint32_t count)
{
    for (uint32_t i = 0; i < s->program_count; ++i)
        if (s->program[i].id == id)
            return true;
    if (s->program_count == POULSBACK_FRAME_SPACE_PROGRAMS)
        return false;
    s->program[s->program_count++] = (struct poulsback_frame_gpu_program){id, words, count, 0};
    return true;
}
static bool space_bo(struct poulsback_frame_space *s, uint32_t handle)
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
static bool record_split(const struct poulsback_frame_fragment *f, bool outputs)
{
    const uint32_t words =
        1u + (uint32_t)__builtin_popcount(f->isp_groups) + sgx535_mte_group_size(SGX535_MTE_PDS) +
        (f->has_viewport ? sgx535_mte_group_size(SGX535_MTE_VIEWPORT) : 0) + (outputs ? 3u : 0);
    return words > SGX535_MTE_EMIT_COUNT;
}
static bool own_outputs(const struct poulsback_frame_gpu_draw *d)
{
    return d->tc_count || d->points || d->clip_planes || (d->fragment && d->fragment->base);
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
static bool pixel_cached(const struct poulsback_frame_writer *w,
                         const struct poulsback_frame_gpu_draw *d)
{
    if (!w->open || own_outputs(d))
        return false; /* charged as distinct */
    const struct poulsback_frame_fragment *f = d->fragment;
    if (f == w->last_fragment && f->id == w->last_id && f->generation == w->last_generation &&
        !w->last_outputs_set)
        return true;
    uint32_t key[MEMO_KEY], words = memo_key(f, NULL, key);
    return memo_find(w, key, words, NULL) != NULL;
}
static uint32_t primary_pds_bytes(const struct poulsback_frame_gpu_draw *d)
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
    /* DS0/DS1 row layout as vertex.c's: each source/descriptor pair then DOUTU0/1, and the
     * moving strides then DOUTU2. */
    uint32_t d0 = 2u * d->element_count + 1u;
    d0 = d0 / 8u * 16u + d0 % 8u;
    uint32_t d1 = strides / 8u * 16u + 8u + strides % 8u;
    uint32_t data = ((d0 > d1 ? d0 : d1) + 4u) & ~3u;
    return 4u * (data + strides + d->element_count + 2u);
}
static bool space_plan(const struct poulsback_frame_writer *w,
                       const struct poulsback_frame_space *in, struct poulsback_frame_space *s,
                       struct frame_limits limit)
{
    static const uint32_t nop[2] = {SGX535_VERTEX_NOP_END_LOW, SGX535_VERTEX_NOP_END_HIGH};
    if (!in->objects || in->objects > POULSBACK_FRAME_MAX_DRAWS ||
        (in->item_count && (in->item_count != in->objects || !in->items)) ||
        in->stream_bytes > POULSBACK_FRAME_VERTEX_BYTES ||
        in->gpu_pds_bytes > POULSBACK_FRAME_PDS_BYTES - POULSBACK_FRAME_GPU_PDS ||
        in->program_count > POULSBACK_FRAME_SPACE_PROGRAMS ||
        in->bo_count > POULSBACK_FRAME_EXTRA_BOS) {
        *s = *in;
        return false;
    }
    memcpy(s, in, offsetof(struct poulsback_frame_space, bo));
    if (in->bo_count)
        memcpy(s->bo, in->bo, in->bo_count * sizeof(*s->bo));
    if (in->program_count)
        memcpy(s->program, in->program, in->program_count * sizeof(*s->program));
    bool memo = true;
    if (s->item_count)
        s->gpu_pds_bytes += PDS_FIRST_START; /* the first program's start may be off the line */
    for (uint32_t i = 0; i < s->item_count; ++i) {
        const struct poulsback_frame_prepare *item = &s->items[i];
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
                if (!space_program(s, STATE_EMIT_ID, NULL, 2))
                    return false;
            }
        } else {
            if (!d->program || !d->element_count ||
                d->element_count > POULSBACK_FRAME_GPU_ELEMENTS || !d->constant_count ||
                d->constant_count > SGX535_VERTEX_CONSTANTS ||
                !space_program(s, NOP_END_ID, nop, 1) ||
                !space_program(s, d->program->id, d->program->words, d->program->instruction_count))
                return false;
            uint32_t primary = primary_pds_bytes(d);
            if (!primary)
                return false;
            s->stream_bytes += d->constant_count * 4u + 15u;
            s->gpu_pds_bytes +=
                pds_charge((d->constant_count <= 16u ? 15u : SGX535_VERTEX_SECONDARY_MAX_WORDS) *
                           4u) +
                pds_charge(primary);
            for (uint32_t k = 0; k < d->element_count; ++k)
                if (!space_bo(s, d->element[k].handle))
                    return false;
            if (!space_bo(s, d->index_handle))
                return false;
            if (d->texture_bo_count > POULSBACK_FRAME_VERTEX_TEXTURES)
                return false;
            for (uint32_t k = 0; k < d->texture_bo_count; ++k)
                if (!space_bo(s, d->texture_bo[k]))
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
                    if (!space_bo(s, f->texture_bo[k]))
                        return false;
                /* an item repeating the previous item's draw takes its pixel state again */
                bool cached = (i && s->items[i - 1u].gpu == d) || (memo && pixel_cached(w, d));
                if (!cached) {
                    memo = false;
                    if (!space_program(s, f->instruction_count ? f->id : NOP_END_ID,
                                       f->instruction_count ? f->words : nop,
                                       f->instruction_count ? f->instruction_count : 1) ||
                        !space_program(s, STATE_EMIT_ID, NULL, 2))
                        return false;
                    const uint32_t records = record_split(f, own_outputs(d)) ? 2u : 1u;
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
    return space_room(w, s, limit);
}
bool poulsback_frame_space_plan(const struct poulsback_frame_writer *w,
                                const struct poulsback_frame_space *in,
                                struct poulsback_frame_space *s)
{
    return space_plan(w, in, s, open_limits(w));
}
bool poulsback_frame_space_quick(const struct poulsback_frame_writer *w,
                                 const struct poulsback_frame_space *in, uint32_t *stream_bytes,
                                 uint32_t *gpu_pds_bytes)
{
    if (!w->open || !w->draw_count || in->objects != 1 || in->item_count != 1 || !in->items ||
        !in->items->shape || !in->items->gpu || in->program_count || in->bo_count)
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
    const uint32_t primary = primary_pds_bytes(d);
    if (!primary || in->stream_bytes > POULSBACK_FRAME_VERTEX_BYTES ||
        in->gpu_pds_bytes > POULSBACK_FRAME_PDS_BYTES)
        return false;
    /* space_plan's charges with a new pixel state of two records, every BO new to the frame */
    uint32_t stream = in->stream_bytes + d->constant_count * 4u + 15u;
    uint32_t pds = in->gpu_pds_bytes + PDS_FIRST_START + pds_charge(primary) +
                   pds_charge(SGX535_VERTEX_SECONDARY_MAX_WORDS * 4u);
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
           w->extra_count + bos <= POULSBACK_FRAME_EXTRA_BOS && place_find(w, NOP_END_ID) &&
           place_find(w, d->program->id) &&
           (!f ||
            (place_find(w, STATE_EMIT_ID) && (!f->instruction_count || place_find(w, f->id))));
}
bool poulsback_frame_quick_agrees(const struct poulsback_frame_writer *w,
                                  const struct poulsback_frame_space *planned,
                                  uint32_t stream_bytes, uint32_t gpu_pds_bytes)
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
    struct poulsback_frame_space planned;
    return !w->open && space_plan(w, s, &planned, frame_limits(pds_bytes, vertex_bytes));
}
static void remember(struct poulsback_frame_writer *w, const struct poulsback_frame_fragment *f,
                     const uint32_t outputs[2], const struct draw *x)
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
                       const uint32_t outputs[2], struct draw *x)
{
    static const uint32_t texfloat = 0;
    static const uint32_t nop_end[2] = {SGX535_VERTEX_NOP_END_LOW, SGX535_VERTEX_NOP_END_HIGH};
    struct sgx535_pixel_pds_request r = {0};
    struct sgx535_pixel_pds pds;
    struct sgx535_mte_state rec = {0};
    uint32_t link, emit_link, nop = 0, emit[4], group[3], sec_words, key[MEMO_KEY], words;
    uint64_t pds_va, sec_va;
    int ret;
    if (!f->id || f->id >= STATE_EMIT_ID || f->per_instance > 1u ||
        (f->per_instance && (!f->instruction_count || f->phase2)) ||
        (f->instruction_count ? !f->words : f->iteration_count || f->constant_count) ||
        f->iteration_count > POULSBACK_FRAME_FRAGMENT_ITERATIONS ||
        sgx535_pixel_pds_outputs(f->iteration_count, f->texture_mask) >
            SGX535_PIXEL_PDS_MAX_OUTPUTS ||
        (f->constant_count && !f->constants) || f->constant_count > 128u || f->isp_groups > 0x3fu ||
        (f->isp_groups && !(f->isp_groups & 1u)) || f->texture_mask >> f->iteration_count ||
        f->texture_bo_count > POULSBACK_FRAME_FRAGMENT_TEXTURES)
        return POULSBACK_REFUSED(-EINVAL);
    if (f == w->last_fragment && f->id == w->last_id && f->generation == w->last_generation &&
        (outputs ? w->last_outputs_set && !memcmp(outputs, w->last_outputs, 8)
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
    if (!sgx535_mte_emit_program(SGX535_MTE_EMIT_COUNT, emit))
        return POULSBACK_REFUSED(-EINVAL);
    /* no pixel program: the PDS's DOUTU names nop.end */
    ret = f->instruction_count
              ? program_place(w, f->id, f->words, f->instruction_count, 1, &link, false)
              : program_place(w, NOP_END_ID, nop_end, 1, 1, &link, false);
    if (!ret)
        ret = program_place(w, STATE_EMIT_ID, emit, 2, 0, &emit_link, false);
    if (!ret && f->constant_count)
        ret = program_place(w, NOP_END_ID, nop_end, 1, 1, &nop, false);
    for (uint32_t i = 0; i < f->texture_bo_count && !ret; i++)
        ret = frame_bo(w, f->texture_bo[i]);
    if (ret)
        return ret;
    r = (struct sgx535_pixel_pds_request){link, f->temps,        f->phase2, f->iteration_count,
                                          {0},  f->texture_mask, {{0}},     f->per_instance};
    memcpy(r.iteration, f->iteration, f->iteration_count * 4u);
    memcpy(r.texture, f->texture, sizeof(r.texture));
    if (!sgx535_pixel_pds_build(&r, &pds) ||
        !sgx535_pixel_pds_dms(f->primary, f->temps, f->constant_count, &group[1]))
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    ret = gpu_pds(w, pds.words, pds.word_count, &pds_va);
    if (ret)
        return ret;
    /* the pds group holds 24 bits of 16-byte units above PDS_EXEC_BASE */
    if (pds_va < PDS_EXEC_BASE || pds_va - PDS_EXEC_BASE >= UINT64_C(1) << 28)
        return POULSBACK_REFUSED(-EINVAL);
    group[0] = 0;
    group[2] = pds_word(pds_va, pds.data_words);
    if (f->constant_count) {
        ret = secondary(w, f->constants, f->constant_count, nop, &sec_va, &sec_words);
        if (ret)
            return ret;
        group[0] = pds_word(sec_va, sec_words);
    }
    /* the record: the draw's ISP groups, the pds group, its viewport, its
     * outputs (F32 texture coordinates: TEXFLOAT 0) */
    isp_groups(&rec, f->isp_groups, f->isp);
    sgx535_mte_set(&rec, SGX535_MTE_PDS, group);
    if (f->has_viewport)
        sgx535_mte_set(&rec, SGX535_MTE_VIEWPORT, f->viewport);
    if (outputs) {
        sgx535_mte_set(&rec, SGX535_MTE_OUTSELECTS, &outputs[0]);
        sgx535_mte_set(&rec, SGX535_MTE_TEXSIZE, &outputs[1]);
        sgx535_mte_set(&rec, SGX535_MTE_TEXFLOAT, &texfloat);
    }
    const bool split = record_split(f, outputs != NULL);
    x->state.count = split ? 2u : 1u;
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
/* INDEXLIST w2's max input instances - 1 (31:28): the conservative 458-PA allowance and the vertex
 * half of the 384-temporary store, at most 16. The temporary count is the one declared in the USE
 * task. Fewer instances than the output partition's vertices must not be sent (HW-SHADER-013):
 * beside a raster the vertex tasks overran the attributes of pixel tasks (the PBE wrote through
 * garbage addresses), and an index list naming one vertex stalled the TA. */
static uint32_t max_instances_field(uint32_t primary_words, uint32_t temps)
{
    uint32_t instances = 458u / primary_words;
    if (instances > 16u)
        instances = 16u;
    if (temps && instances > 192u / temps)
        instances = 192u / temps;
    return instances - 1u;
}

static int draw_gpu(struct poulsback_frame_writer *w, const poulsback_frame_shape *s,
                    const struct poulsback_frame_gpu_draw *d)
{
    /* TEXSIZE per texture coordinate of 1-4 components (HW-TEX-003): U 0,
     * UV 1, UVS 3, UVST 7 (EMGD's varyings are UVST); three components are
     * U, V and S, the third a cube's or volume's coordinate */
    static const uint8_t texsize[5] = {0, 0, 1, 3, 7};
    const struct sgx535_window_mesh_request *m = &s->mesh.scene.foreground;
    uint32_t outputs = d->color ? 8u : 4u, selects[2] = {0, 0}, size, part, instances;
    uint32_t primary_words = 0;
    struct sgx535_vertex_pds_layout layout = {d->element_count, {{0}}, {0}};
    struct sgx535_vertex_pds vpds;
    struct state *fs;
    struct group *g;
    struct draw *x;
    uint32_t link, nop, sec_words, secondary_words;
    uint64_t vpds_va, sec_va;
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
        layout.element[e] = (struct sgx535_vertex_pds_element){primary_words, a->dwords, a->stride};
        primary_words += (a->dwords + 3u) & ~3u;
    }
    if (primary_words > SGX535_VERTEX_ATTRIBUTES)
        return POULSBACK_REFUSED(-EINVAL);
    /* POSITION and W, then the texture coordinates, a point's size and the clip planes' dwords
     * (PLANE0.. in the selects) */
    if (own_outputs(d)) {
        /* a BASE colour is the draw's colour, the first four outputs after POSITION: TC[0] when
         * the draw names its coordinates, else the group's TC0 */
        const bool base = d->fragment && d->fragment->base;
        const uint32_t first = base && d->tc_count ? 1u : 0u;
        if (base && (!d->color || (d->tc_count && d->tc[0] != 4u)))
            return POULSBACK_REFUSED(-EINVAL);
        outputs = base ? 8u : 4u;
        for (uint32_t t = first; t < d->tc_count; t++) {
            if (!d->tc[t] || d->tc[t] > 4u)
                return POULSBACK_REFUSED(-EINVAL);
            outputs += d->tc[t];
            selects[1] |= (uint32_t)texsize[d->tc[t]] << 3u * (t - first);
        }
        outputs += d->points + d->clip_planes;
        selects[0] = outputs << 24 | 1u << 12 | (base ? 1u << 11 : 0u) |
                     (d->points ? 1u << 8 : 0u) | ((1u << d->clip_planes) - 1u);
    }
    /* EMGD's partition rule: vertices of whole 16-byte units, up to 16 in 64
     * dwords */
    size = (outputs + 3u) & ~3u;
    instances = max_instances_field(primary_words, d->program->temps);
    part = 64u / size > 16u ? 15u : 64u / size - 1u;
    /* Every output vertex needs a declared input instance (HW-SHADER-013). */
    if (part > instances)
        part = instances;
    if (m->order != SGX535_WINDOW_MESH_DEINDEXED || m->version != SGX535_WINDOW_MESH_CLIP_VERSION ||
        !m->width || !m->height || m->width > 2048 || m->height > 2048 ||
        d->color != (m->interpolation != SGX535_WINDOW_MESH_NO_INPUT) ||
        d->flat != (m->interpolation == SGX535_VARYING_FLAT_REPLICATED))
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    if (w->window_bytes > TA_WINDOW - WINDOW_GPU_DRAW)
        return -ENOSPC;
    ret = poulsback_frame_group_for(w, s, d->flat, &fs, &g);
    if (ret)
        return ret;
    if (w->prepared && (!g->t[w->prepared_f32].built ||
                        (g->inputs && (!g->flat || d->fragment) && !w->prepared_f32)))
        return -EINVAL;
    ret = programs(w, d->program, &nop, &link);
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
    sgx535_vertex_task(link, d->program->temps, d->program->per_instance, layout.task);
    {
        uint32_t vidx =
            (layout.task[0] ^ layout.element_count ^ layout.element[0].stride) & (VPDS_MEMOS - 1u);
        if (w->vpds_memo[vidx].valid &&
            !memcmp(&w->vpds_memo[vidx].layout, &layout, sizeof(layout))) {
            vpds = w->vpds_memo[vidx].vpds;
        } else {
            if (sgx535_vertex_pds_build(&layout, &vpds) != SGX535_VERTEX_OK)
                return POULSBACK_REFUSED(-EOPNOTSUPP);
            w->vpds_memo[vidx].valid = true;
            w->vpds_memo[vidx].layout = layout;
            w->vpds_memo[vidx].vpds = vpds;
        }
    }
    if (d->program->per_instance)
        POULSBACK_TRACE("vs: per-instance program %llu task %08x,%08x,%08x primary %u temps %u "
                        "input-bound %u output-partition %u\n",
                        (unsigned long long)d->program->id, layout.task[0], layout.task[1],
                        layout.task[2], primary_words, d->program->temps, instances + 1u,
                        part + 1u);
    for (uint32_t e = 0; e < d->element_count; e++)
        vpds.words[vpds.source_word[e]] = (uint32_t)d->element[e].address;
    if (d->constants_serial && d->constants_serial == w->secondary.serial &&
        d->program->id == w->secondary.program)
        sec_va = w->secondary.va, sec_words = w->secondary.data_words;
    else
        ret = secondary(w, d->constants, d->constant_count, nop, &sec_va, &sec_words);
    if (!ret)
        ret = gpu_pds(w, vpds.words, vpds.word_count, &vpds_va);
    if (!ret)
        ret = frame_bo(w, d->index_handle);
    if (!ret && d->fragment)
        ret =
            pixel_state(w, d->fragment, own_outputs(d) ? selects : NULL, &w->draws[w->draw_count]);
    if (ret)
        return ret;
    /* The entry after the template's STATE: a SECONDARY STATE per USE pipe
     * (EMGD's: its data and SA sizes in 16-byte units), then the INDEXLIST
     * (EMGD's partition rule; flat: vertex 2). */
    x = &w->draws[w->draw_count];
    secondary_words = sec_words / 4u << 26 | 0x00010100u | (d->constant_count + 3u) / 4u;
    x->tail[0] = x->tail[2] = 0x40000000u | (uint32_t)(sec_va >> 4);
    x->tail[1] = secondary_words | 1u << 13;
    x->tail[3] = secondary_words | 2u << 13;
    /* VDM type 29:26: TRIS 0, LINES 1, POINTS 2, EDGETRIS 5 */
    x->tail[4] = 0x81400000u |
                 (d->points  ? 2u << 26
                  : d->lines ? 1u << 26
                  : d->edges ? 5u << 26
                             : 0u) |
                 d->count;
    x->tail[5] = (uint32_t)d->index_address;
    x->tail[6] = instances << 28 | (d->index32 ? 1u << 24 : 0) |
                 (d->flat ? (d->lines ? 1u : 2u) << 25 : 0); /* a line's last vertex is 1 */
    x->tail[7] = part << 28 | (uint32_t)(vpds_va >> 4);
    x->tail[8] = size / 4u << 25 | (part < 3u ? part : 3u) << 23 | primary_words / 4u << 8 |
                 vpds.data_words / 4u;
    x->g = g;
    x->offset = x->count = 0;
    x->gpu = true;
    x->pixel = d->fragment != NULL;
    w->fs = fs;
    /* A backend program iterates the colour from its TC (TC0, or TC1 behind gl_PointCoord), which
     * the F32 family's templates deliver (V0 exchanges R and B;
     * docs/internals/compiler/fragment.md#window-integration). */
    w->f32 |= g->inputs && (!g->flat || x->pixel);
    if (!w->clear_captured) {
        w->clear_argb = s->mesh.scene.packed_background_argb;
        w->clear_captured = true;
    }
    if (POULSBACK_SELFCHECK && !within_plan(w, 0))
        return POULSBACK_REFUSED(-EPROTO);
    w->secondary.program = d->program->id, w->secondary.serial = d->constants_serial;
    w->secondary.va = sec_va, w->secondary.data_words = sec_words;
    w->window_bytes += draw_ta_bytes(x);
    w->draw_count++;
    w->ta_samples |= d->texture_bo_count != 0;
    use_draw(w, !d->fragment || sgx535_isp_uses_zs(d->fragment->isp, d->fragment->isp_groups),
             !d->fragment || sgx535_isp_writes_zs(d->fragment->isp, d->fragment->isp_groups),
             d->fragment && d->fragment->has_viewport ? d->cover : NULL);
    return 0;
}
int poulsback_frame_draw_gpu(struct poulsback_frame_writer *w, const poulsback_frame_shape *s,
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

/* Both draws are already prepared in one reservation. A later failure must leave no first face in
 * the unsubmitted frame. */
int poulsback_frame_draw_gpu_pair(struct poulsback_frame_writer *w,
                                  const poulsback_frame_shape *const shape[2],
                                  const struct poulsback_frame_gpu_draw draw[2])
{
    if (!w || !w->open || !w->prepared || !shape || !shape[0] || !shape[1] || !draw)
        return POULSBACK_REFUSED(-EINVAL);
    unsigned matched = 0;
    for (uint32_t i = 0; i < w->resolved_count; ++i)
        if (w->resolved[i].shape == shape[matched] &&
            w->resolved[i].gpu_flat == draw[matched].flat && ++matched == 2)
            break;
    if (matched != 2)
        return POULSBACK_REFUSED(-EINVAL);
    struct poulsback_frame_writer *before = malloc(sizeof(*before));
    if (!before)
        return -ENOMEM;
    memcpy(before, w, sizeof(*before));
    int e = draw_gpu(w, shape[0], &draw[0]);
    if (!e)
        e = draw_gpu(w, shape[1], &draw[1]);
    if (e)
        memcpy(w, before, sizeof(*w));
    else
        w->last_fragment = NULL; /* pair fragments are draw-owned snapshots */
    free(before);
    return e == -ENOSPC ? POULSBACK_REFUSED(-EOPNOTSUPP) : e;
}

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_frame.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_refuse.h"
#include "sgx535_engine121.h"
#include "sgx535_isp_words.h"
#include "sgx535_texture_words.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "poulsback_frame_private.h"
#include "sgx535_bytes.h"

static const uint32_t bo_class[SGX535_FRAME_MEMORIES] = {
    [SGX535_FRAME_PDS] = POULSBACK_BO_CLASS_PDS,
    [SGX535_FRAME_VERTEX_CODE] = POULSBACK_BO_CLASS_CODE,
    [SGX535_FRAME_FRAGMENT_CODE] = POULSBACK_BO_CLASS_CODE,
    [SGX535_FRAME_VERTICES] = POULSBACK_BO_CLASS_GENERAL};
/* A code arena's first chunk is CODE_FIRST_CHUNK. */
static uint32_t arena_bytes(unsigned which, uint32_t chunk)
{
    return which == SGX535_FRAME_PDS ? 65536u : code_chunk_bytes(chunk, ARENA_CODE_CHUNK);
}
static uint32_t arena_chunks(unsigned which)
{
    return which == SGX535_FRAME_PDS ? ARENA_PDS_CHUNKS : ARENA_CHUNKS;
}

void poulsback_frame_put(const struct poulsback_frame_bo *bo, uint64_t offset, const void *data,
                         uint32_t bytes)
{
    struct poulsback_code *c = bo->code;
    if (c) {
        const uint32_t from = (uint32_t)offset & ~7u, to = align((uint32_t)offset + bytes, 8);
        if (!memcmp(bo->map + offset, data, bytes))
            return;
        if (c->from == c->to) {
            c->next = *c->list;
            *c->list = c;
            c->from = from, c->to = to;
        }
        c->from = from < c->from ? from : c->from;
        c->to = to > c->to ? to : c->to;
    }
    memcpy(bo->map + offset, data, bytes);
}

/* G and S lie in frames of one state, which has the shape's other fields. */
static bool group_is(const struct group *g, const struct poulsback_frame_shape *s)
{
    return g->shape.shade == s->shade && g->shape.cull == s->cull &&
           (s->shade != POULSBACK_FRAME_SOLID ||
            !memcmp(g->shape.colour, s->colour, sizeof(s->colour)));
}

static void state_bo_free(struct poulsback_frame_writer *w, enum sgx535_frame_memory memory,
                          struct poulsback_frame_bo *bo)
{
    if (bo_class[memory] == POULSBACK_BO_CLASS_CODE)
        w->state_code -= bo->size;
    w->ops.free(w->ops.data, bo);
}
static void state_free(struct poulsback_frame_writer *w, struct state *fs)
{
    if (!fs)
        return;
    for (uint32_t i = 0; i < fs->group_count; i++)
        free(fs->groups[i]);
    for (unsigned i = 0; i < SGX535_FRAME_MEMORIES; i++)
        if (fs->bo[i].handle)
            state_bo_free(w, i, &fs->bo[i]);
    for (unsigned i = 0; i < ARENAS; i++) {
        struct arena *a = &fs->arena[i];
        for (uint32_t k = 0; k < a->count; k++)
            state_bo_free(w, i, &a->bo[k]);
        memset(a, 0, sizeof(*a));
    }
    free(fs);
}
/* Frees the least recently used state other than KEEP and the open frame's; false when none. */
static bool state_evict(struct poulsback_frame_writer *w, const struct state *keep)
{
    struct state **slot = NULL;
    for (unsigned i = 0; i < STATES; i++)
        if (w->states[i] && w->states[i] != keep && w->states[i] != w->fs &&
            (!slot || w->states[i]->last_use < (*slot)->last_use))
            slot = &w->states[i];
    if (!slot)
        return false;
    /* No drain: closing a BO waits for its own jobs and keeps a busy
     * mapping held (kernel bo_close); an unknown slot refuses earlier. */
    state_free(w, *slot);
    *slot = NULL;
    return true;
}
/* A BO of MEMORY for state KEEP: a CODE one first evicts other states while the states' CODE
 * would pass STATE_CODE_BYTES. */
static int state_alloc(struct poulsback_frame_writer *w, const struct state *keep,
                       enum sgx535_frame_memory memory, uint64_t bytes,
                       struct poulsback_frame_bo *bo)
{
    const bool code = bo_class[memory] == POULSBACK_BO_CLASS_CODE;
    while (code && w->state_code + bytes > STATE_CODE_BYTES && state_evict(w, keep))
        ;
    const int ret = w->ops.alloc(w->ops.data, bo_class[memory], bytes, bo);
    if (!ret && code)
        w->state_code += bo->size;
    return ret;
}
/* Drops every kind's state of FS, once no job reads it, and refills its arenas from their first
 * chunk. */
static int state_reset_kinds(struct poulsback_frame_writer *w, struct state *fs)
{
    int ret = w->ops.idle(w->ops.data);
    if (ret)
        return ret;
    for (uint32_t i = 0; i < fs->group_count; i++)
        fs->groups[i]->built = false;
    for (unsigned i = 0; i < ARENAS; i++)
        fs->arena[i].current = fs->arena[i].used = 0;
    return 0;
}

static bool state_is(const struct state *fs, const struct poulsback_frame_shape *s)
{
    return fs->width == s->width && fs->height == s->height && fs->no_depth == s->no_depth;
}

/* 0, or a negative errno (an idle failure keeps its own). */
static int poulsback_frame_state_get(struct poulsback_frame_writer *w,
                                     const struct poulsback_frame_shape *s, struct state **out)
{
    struct state *fs, **slot = NULL;
    if (!s->width || !s->height || s->width > 2048 || s->height > 2048)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    for (unsigned i = 0; i < STATES; i++) {
        fs = w->states[i];
        if (fs && state_is(fs, s)) {
            *out = fs;
            return 0;
        }
        if (!fs)
            slot = slot ? slot : &w->states[i];
    }
    if (!slot && state_evict(w, NULL))
        for (unsigned i = 0; !slot && i < STATES; i++)
            if (!w->states[i])
                slot = &w->states[i];
    if (!slot)
        return -ENOMEM;
    fs = calloc(1, sizeof(*fs));
    if (!fs)
        return -ENOMEM;
    fs->width = s->width;
    fs->height = s->height;
    fs->no_depth = s->no_depth;
    fs->stride = (s->width * 4u + 127u) & ~127u;
    *slot = fs;
    *out = fs;
    return 0;
}

/* state_reset_kinds, and frees the groups: only while no draw names one. */
static int state_drop_groups(struct poulsback_frame_writer *w, struct state *fs)
{
    int ret = state_reset_kinds(w, fs);
    if (ret)
        return ret;
    for (uint32_t i = 0; i < fs->group_count; i++)
        free(fs->groups[i]);
    fs->group_count = 0;
    fs->last_group = NULL;
    return 0;
}

/* The group of frame state FS for SHAPE, in *OUT. 0, a negative errno, or
 * POULSBACK_PREPARE_NO_FIT: the groups are full. */
static int poulsback_frame_group_get(struct state *fs, const struct poulsback_frame_shape *s,
                                     struct group **out)
{
    struct group *g;
    if (fs->last_group && group_is(fs->last_group, s)) {
        *out = fs->last_group;
        return 0;
    }
    for (uint32_t i = 0; i < fs->group_count; i++)
        if (group_is(fs->groups[i], s)) {
            *out = fs->last_group = fs->groups[i];
            return 0;
        }
    /* here, where a new colour comes in: a refused one takes no group and no arena space */
    for (uint32_t i = 0; s->shade == POULSBACK_FRAME_SOLID && i < 4u; i++)
        if (!finite(s->colour[i]))
            return POULSBACK_REFUSED(-EOPNOTSUPP);
    if (fs->group_count == GROUPS)
        return POULSBACK_PREPARE_NO_FIT;
    g = calloc(1, sizeof(*g));
    if (!g)
        return -ENOMEM;
    g->shape = *s;
    g->inputs = s->shade != POULSBACK_FRAME_SOLID;
    fs->groups[fs->group_count++] = g;
    *out = fs->last_group = g;
    return 0;
}

/* The group the last prepare resolved for a draw of SHAPE, once; else NULL, and what that prepare
 * reserved is no draw's any more. The frame state is w->fs. */
struct group *poulsback_frame_resolved(struct poulsback_frame_writer *w,
                                       const struct poulsback_frame_shape *s)
{
    for (uint32_t i = w->resolved_next; w->prepared && i < w->resolved_count; i++)
        if (w->resolved[i].shape == s) {
            w->resolved[i].shape = NULL;
            while (w->resolved_next < w->resolved_count && !w->resolved[w->resolved_next].shape)
                w->resolved_next++;
            return w->resolved[i].g;
        }
    w->resolved_count = w->resolved_next = 0;
    return NULL;
}

/* FS's words. INPUTS: the draws that share its vertex program have a colour. */
static int state_build(struct poulsback_frame_writer *w, struct state *fs, bool inputs)
{
    int ret = 0;
    w->state_builds++;
    for (unsigned i = 0; !ret && i < SGX535_FRAME_MEMORIES; i++)
        ret = state_alloc(w, fs, i, SGX535_FRAME_STATE_BYTES, &fs->bo[i]);
    if (!ret && !w->core->state(fs->bo, fs->width, fs->height, inputs, &fs->words))
        ret = POULSBACK_REFUSED(-EOPNOTSUPP);
    fs->built = !ret;
    if (ret) {
        for (unsigned i = 0; i < SGX535_FRAME_MEMORIES; i++)
            if (fs->bo[i].handle)
                state_bo_free(w, i, &fs->bo[i]);
        memset(fs->bo, 0, sizeof(fs->bo));
    }
    return ret;
}

static int arena_place(struct poulsback_frame_writer *w, struct state *fs, unsigned which,
                       uint32_t bytes, uint32_t alignment, struct sgx535_frame_place *place)
{
    struct arena *a = &fs->arena[which];
    uint32_t at = align(a->used, alignment);
    if (!a->count || at + bytes > arena_bytes(which, a->current)) {
        uint32_t next = a->count ? a->current + 1u : 0;
        while (next < arena_chunks(which) && bytes > arena_bytes(which, next))
            next++;
        if (next == arena_chunks(which))
            return POULSBACK_PREPARE_NO_FIT;
        /* a chunk skipped as too small is made too */
        while (a->count <= next) {
            int ret = state_alloc(w, fs, which, arena_bytes(which, a->count), &a->bo[a->count]);
            if (ret)
                return ret;
            a->count++;
        }
        a->current = next;
        at = 0;
    }
    *place = (struct sgx535_frame_place){&a->bo[a->current], at};
    a->used = at + bytes;
    return 0;
}
/* The state of G's draws, placed in FS's arenas. */
static int kind_build(struct poulsback_frame_writer *w, struct state *fs, struct group *g)
{
    struct sgx535_frame_place at[SGX535_FRAME_PARTS] = {{0}};
    for (unsigned i = 0; i < SGX535_FRAME_PARTS; i++) {
        enum sgx535_frame_memory memory;
        uint32_t bytes, alignment;
        if (!sgx_frame_part(w->core, i, g->inputs, g->inputs != fs->words.colours, &memory, &bytes,
                            &alignment))
            continue;
        const int ret = arena_place(w, fs, memory, bytes, alignment, &at[i]);
        if (ret)
            return ret;
    }
    g->built = w->core->kind(&fs->words, &g->shape, at, &g->kind);
    return g->built ? 0 : POULSBACK_REFUSED(-EOPNOTSUPP);
}

/* A reservation changes caches only. The kinds' state is recycled only in the frame's first one. */
int poulsback_frame_prepare(struct poulsback_frame_writer *w, const struct poulsback_frame_space *s,
                            const struct poulsback_frame_prepare *in, uint32_t count)
{
    struct group *groups[POULSBACK_FRAME_MAX_DRAWS];
    struct poulsback_frame_plan planned;
    struct state *fs;
    int e;
    if (!w->open || !in || !count || in != s->items || count != s->item_count ||
        count != s->objects || count > POULSBACK_FRAME_MAX_DRAWS)
        return -EINVAL;
    for (uint32_t i = 0; POULSBACK_SELFCHECK && i < count; i++) {
        const struct poulsback_frame_gpu_draw *const d = in[i].gpu;
        if (d && (d->program->core != w->core->use ||
                  (d->fragment && d->fragment->core != w->core->use)))
            return POULSBACK_REFUSED(-EINVAL);
    }
    uint32_t stream_bytes, gpu_pds_bytes;
    const bool quick = poulsback_frame_space_quick(w, s, &stream_bytes, &gpu_pds_bytes);
    if (!quick || POULSBACK_SELFCHECK) {
        const bool fits = poulsback_frame_space_plan(w, s, &planned);
        if (POULSBACK_SELFCHECK && quick &&
            !(fits && poulsback_frame_quick_agrees(w, &planned, stream_bytes, gpu_pds_bytes)))
            return POULSBACK_REFUSED(-EPROTO);
        if (!fits)
            return POULSBACK_PREPARE_NO_FIT;
    }
    if (w->fs && state_is(w->fs, in[0].shape)) {
        fs = w->fs;
    } else {
        e = poulsback_frame_state_get(w, in[0].shape, &fs);
        if (e)
            return e;
        if (w->fs && fs != w->fs)
            return -EOPNOTSUPP;
    }
    /* Caches are emptied only before a frame's first operation: then no draw names a group. Room up
     * front for COUNT new groups when COUNT is within GROUPS; past it, only for the first item, and
     * more new groups than GROUPS do not fit. */
    const bool first = !w->prepared;
    if (first && count <= GROUPS && fs->group_count > GROUPS - count &&
        (e = state_drop_groups(w, fs)))
        return e;
    for (uint32_t i = 0; i < count; ++i) {
        if (!state_is(fs, in[i].shape))
            return -EOPNOTSUPP;
        e = poulsback_frame_group_get(fs, in[i].shape, &groups[i]);
        if (e == POULSBACK_PREPARE_NO_FIT && first && !i && !(e = state_drop_groups(w, fs)))
            e = poulsback_frame_group_get(fs, in[i].shape, &groups[i]);
        if (e)
            return e;
    }
    e = !fs->built ? state_build(w, fs, groups[0]->inputs) : 0;
    bool reset = false;
    for (uint32_t i = 0; !e && i < count; ++i) {
        if (!groups[i]->built) {
            /* A kind may grow any of the arenas, even if a later build fails.
             * End before touching one if this operation borrows a place. A quick
             * reservation has no exact count until the plan runs here. */
            if (quick && !POULSBACK_SELFCHECK && !poulsback_frame_space_plan(w, s, &planned))
                return POULSBACK_PREPARE_NO_FIT;
            if (planned.total_extra > POULSBACK_FRAME_EXTRA_BOS)
                return POULSBACK_PREPARE_NO_FIT;
            e = kind_build(w, fs, groups[i]);
        }
        if (e == POULSBACK_PREPARE_NO_FIT && first && !reset) {
            reset = true;
            e = state_reset_kinds(w, fs);
            i = UINT32_MAX;
        }
    }
    if (!e && !quick)
        e = poulsback_frame_programs_prepare(w, &planned);
    if (!e) {
        w->fs = fs, w->prepared = true;
        for (uint32_t i = 0; i < count; ++i)
            w->resolved[i].shape = in[i].shape, w->resolved[i].g = groups[i];
        w->resolved_count = count;
        w->resolved_next = 0;
        if (POULSBACK_SELFCHECK) {
            w->plan.draws = w->draw_count + count;
            w->plan.stream = w->vertex_bytes + planned.stream_bytes;
            w->plan.pds = w->gpu_pds_bytes + planned.gpu_pds_bytes;
            w->plan.places = w->places;
        }
        if (!w->clear_captured) {
            w->clear_argb = in[0].shape->clear_argb;
            w->clear_captured = true;
        }
    }
    return e;
}

int poulsback_frame_writer_create(const struct poulsback_frame_bo_ops *ops, enum sgx_use_core core,
                                  struct poulsback_frame_writer **out)
{
    struct poulsback_frame_writer *w = calloc(1, sizeof(*w));
    uint16_t *sequence = malloc(POULSBACK_FRAME_SEQUENCE * 2u);
    int ret = core >= SGX_USE_CORES ? -EINVAL : w && sequence ? 0 : -ENOMEM;
    /* glDrawArrays' indices */
    if (!ret) {
        w->ops = *ops;
        w->core = sgx_frame_core_of(core);
        ret = w->ops.alloc(w->ops.data, POULSBACK_BO_CLASS_GENERAL, POULSBACK_FRAME_SEQUENCE * 2u,
                           &w->indices);
    }
    if (ret) {
        free(sequence);
        free(w);
        return ret;
    }
    for (uint32_t i = 0; i < POULSBACK_FRAME_SEQUENCE; i++)
        sequence[i] = (uint16_t)i;
    memcpy(w->indices.map, sequence, POULSBACK_FRAME_SEQUENCE * 2u);
    free(sequence);
    *out = w;
    return 0;
}
void poulsback_frame_writer_destroy(struct poulsback_frame_writer *w)
{
    if (!w)
        return;
    for (unsigned i = 0; i < STATES; i++)
        state_free(w, w->states[i]);
    for (unsigned i = 0; i < w->program_chunks; i++)
        w->ops.free(w->ops.data, &w->program[i]);
    w->ops.free(w->ops.data, &w->indices);
    free(w);
}
static void memo_reset(struct poulsback_frame_writer *w)
{
    if (!++w->memo_epoch) {
        memset(w->memo, 0, sizeof(w->memo));
        w->memo_epoch = 1;
    }
}
/* The states go with the programs, which their kinds of draw name: the writer is as a new one. */
uint64_t poulsback_frame_writer_trim(struct poulsback_frame_writer *w)
{
    if (!w || w->open)
        return 0;
    uint64_t freed = w->state_code;
    for (unsigned i = 0; i < STATES; i++) {
        state_free(w, w->states[i]);
        w->states[i] = NULL;
    }
    w->fs = NULL;
    for (unsigned i = 0; i < w->program_chunks; i++) {
        freed += w->program[i].size;
        w->ops.free(w->ops.data, &w->program[i]);
    }
    w->program_chunks = w->program_current = w->program_used = w->places = 0;
    memset(w->place_hash, 0, sizeof(w->place_hash));
    w->last_fragment = NULL;
    memo_reset(w); /* a memo names a state's tasks */
    return freed;
}
struct poulsback_frame_use *poulsback_frame_use(struct poulsback_frame_writer *w)
{
    w->use.bo_pressure = 100u * w->extra_count >= 85u * frame_extra_limit(w);
    return &w->use;
}
static void frame_reset(struct poulsback_frame_writer *w)
{
    w->resolved_count = w->resolved_next = 0;
    w->load = w->prepared = false;
    w->load_code = w->load_object = NULL;
    w->fs = NULL;
    w->clear_captured = w->sampled = false;
    memset(w->offset, 0, sizeof(w->offset));
    w->draw_count = w->vertex_bytes = w->gpu_pds_bytes = w->extra_count = w->window_bytes = 0;
    w->after_points_bytes = 0;
    w->ta_samples = w->points = false;
    memo_reset(w); /* a memo names this frame's state tasks */
    w->last_fragment = NULL;
    w->secondary.serial = 0;
}
void poulsback_frame_begin(struct poulsback_frame_writer *w, const struct poulsback_frame_bo *pds,
                           const struct poulsback_frame_bo *vertices,
                           const struct poulsback_frame_bo *background_code,
                           const struct poulsback_frame_bo *background_object)
{
    frame_reset(w);
    w->open = true;
    w->cont_code = w->cont_object = NULL;
    w->pds = *pds;
    w->vertices = *vertices;
    w->background_code = *background_code;
    w->background_object = *background_object;
}
bool poulsback_frame_open(const struct poulsback_frame_writer *w)
{
    return w->open;
}
void poulsback_frame_discard(struct poulsback_frame_writer *w)
{
    frame_reset(w);
}
void poulsback_frame_offset(struct poulsback_frame_writer *w, const uint32_t words[3])
{
    memcpy(w->offset, words, sizeof(w->offset));
}
void poulsback_frame_load(struct poulsback_frame_writer *w, const struct poulsback_frame_bo *code,
                          const struct poulsback_frame_bo *object)
{
    w->load = w->open;
    w->load_code = w->load ? code : NULL;
    w->load_object = w->load ? object : NULL;
}
void poulsback_frame_continuation(struct poulsback_frame_writer *w,
                                  const struct poulsback_frame_bo *code,
                                  const struct poulsback_frame_bo *object)
{
    w->cont_code = w->open ? code : NULL;
    w->cont_object = w->open ? object : NULL;
}
uint32_t poulsback_frame_draws(const struct poulsback_frame_writer *w)
{
    return w->open ? w->draw_count : 0;
}
void poulsback_frame_abort(struct poulsback_frame_writer *w)
{
    w->open = false;
}
uint64_t poulsback_frame_depth_bytes(uint32_t width, uint32_t height)
{
    return (uint64_t)((width + 31u) & ~31u) * 4u * ((height + 31u) & ~31u);
}
int poulsback_frame_extent(const struct poulsback_frame_writer *w, uint32_t *width,
                           uint32_t *height, uint64_t *depth_bytes)
{
    if (!w->open || !w->fs)
        return -EINVAL;
    *width = w->fs->width;
    *height = w->fs->height;
    *depth_bytes = page_up(poulsback_frame_depth_bytes(w->fs->width, w->fs->height));
    return 0;
}

static int draw_cpu(struct poulsback_frame_writer *w, const struct poulsback_frame_shape *s,
                    const struct poulsback_frame_vertices *in)
{
    struct group *g;
    struct draw x = {0};
    uint32_t bytes;
    int ret;
    if (!w->open || !in->count || in->count % 3u || !in->clip)
        return POULSBACK_REFUSED(-EINVAL);
    if (s->shade != POULSBACK_FRAME_SOLID || !s->width || !s->height || s->width > 2048 ||
        s->height > 2048)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    if (w->window_bytes > TA_WINDOW - window_cpu_draw(w->core))
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    g = poulsback_frame_resolved(w, s);
    if (!g)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    /* the ISP record is stream data, so it goes before the vertices */
    if (in->isp_groups && (ret = poulsback_frame_cpu_state(w, in, &x)))
        return ret;
    bytes = in->count * 16u;
    w->vertex_bytes = align(w->vertex_bytes, 16);
    if (w->vertex_bytes > w->vertices.size || bytes > w->vertices.size - w->vertex_bytes)
        return POULSBACK_REFUSED(-E2BIG);
    for (uint32_t i = 0; POULSBACK_SELFCHECK && i < in->count * 4u; i++)
        if (!finite(in->clip[i]))
            return POULSBACK_REFUSED(-EOPNOTSUPP);
    memcpy(w->vertices.map + w->vertex_bytes, in->clip, bytes);
    x.g = g, x.offset = w->vertex_bytes, x.count = in->count, x.pixel = in->isp_groups != 0;
    if (POULSBACK_SELFCHECK && !within_plan(w, bytes))
        return POULSBACK_REFUSED(-EPROTO);
    w->draws[w->draw_count++] = x;
    w->window_bytes += VERTEX_PDS_DRAW + draw_ta_bytes(w->core, &x);
    w->vertex_bytes += bytes;
    /* a polygon offset's object draws nothing, and its words are no tests */
    const bool tests = !in->isp_groups || !sgx545_isp_is_offset(in->isp[0]);
    use_draw(w, tests && sgx535_isp_uses_zs(in->isp, in->isp_groups),
             tests && sgx535_isp_writes_zs(in->isp, in->isp_groups), in->cover);
    return 0;
}
int poulsback_frame_draw(struct poulsback_frame_writer *w, const struct poulsback_frame_shape *s,
                         const struct poulsback_frame_vertices *in)
{
    const uint32_t stream = w->vertex_bytes, pds = w->gpu_pds_bytes;
    const int ret = draw_cpu(w, s, in);
    /* a refusal takes back the stream and PDS bytes its ISP record and state task used */
    if (ret)
        w->vertex_bytes = stream, w->gpu_pds_bytes = pds;
    return ret;
}

/* A chain scratch's bytes, with a stencil plane or without; the bytes without one are the stencil
 * plane's offset. No job's own size enters it. */
static uint64_t chain_bytes(const struct poulsback_frame_depth_chain *c, bool stencil)
{
    return poulsback_frame_scratch_bytes(c->pitch, c->rows, stencil);
}

/* NULL when the job is an ordinary one. */
static const struct poulsback_frame_depth_chain *chain_of(const struct poulsback_frame_buffer *d)
{
    const struct poulsback_frame_depth_chain *c = d->chain;
    return c && (c->load_scratch || c->store_scratch) ? c : NULL;
}

/* What a chain's caller keeps true: the frame has a depth, a job that loads the scratch loads its
 * colour too (so its TA stream has no depth clear), and the scratch holds its planes and is no BO
 * the job lists otherwise (SUBMIT refuses one listed twice). */
static bool chain_valid(const struct poulsback_frame_writer *w,
                        const struct poulsback_frame_buffer *target,
                        const struct poulsback_frame_buffer *depth)
{
    const struct poulsback_frame_depth_chain *c = chain_of(depth);
    if (!POULSBACK_SELFCHECK || !c)
        return true;
    for (uint32_t i = 0; i < w->extra_count; i++)
        if (w->extra[i] == c->scratch_handle)
            return false;
    /* The last job may discard the attachment. An intermediate job owes its successor
     * the scratch, regardless of any eventual discard. */
    return !w->fs->no_depth && (!depth->no_depth_store || !c->store_scratch) &&
           (w->load || !c->load_scratch) && (!c->load_scratch || !depth->no_depth_load) &&
           c->scratch_handle != depth->handle && c->scratch_handle != target->handle &&
           c->pitch >= (((depth->stride ? depth->stride / 4u : w->fs->width) + 31u) & ~31u) &&
           c->rows >= w->fs->height && c->scratch_size >= chain_bytes(c, c->stencil);
}

/* The clear program holds its colour, so each colour has a place of its own in the slot's code BO,
 * by a hash into the 64 places after the sampled background's program. Colours that take turns then
 * change no code. */
static uint32_t constant_code_at(uint32_t argb)
{
    return 1536u + 32u * (argb * UINT32_C(0x9e3779b1) >> 26);
}
uint32_t poulsback_frame_load_pitch(uint32_t width, uint32_t height)
{
    /* The background's positions fit up to the 2048-pixel render maximum. */
    if (!width || !height || width > 2048 || height > 2048)
        return 0;
    return ((width + 31u) & ~31u) * 4u;
}
/* The background that loads TARGET into a render of WIDTH x HEIGHT: one level of the target's
 * stored form, nearest and clamped, so the tile's pixel comes back as the target holds it: 16-bit
 * forms as U8X4, A8 and R8 as replicated U8, R8G8 as U88. False: no such texture, or the core's unit
 * does not replicate and the one byte would come back where the store does not take it.
 *
 * B8G8R8A8 rows are a texture of TEXTURE_WIDTH texels, the unregioned frame's logical width (a
 * region samples its left texels) or, where the rows are wider than the frame, their own width: a
 * box of them is sampled COLUMN texels into the whole rows, so the texture ends where they do. A
 * twiddled square level is sampled at its size; other rows as the render's width, or the rows' own
 * when the render is narrower, their pitch the texture unit's (rows of 32 texels). */
static bool target_background(const struct sgx_frame_core *core,
                              const struct poulsback_frame_buffer *target, uint32_t width,
                              uint32_t height, uint32_t texture_width,
                              struct poulsback_frame_background *out)
{
    static const uint8_t texel[] = {SGX535_TEXEL_B8G8R8A8_UNORM,
                                    SGX535_TEXEL_B5G6R5_UNORM,
                                    SGX535_TEXEL_B5G5R5A1_UNORM,
                                    SGX535_TEXEL_B4G4R4A4_UNORM,
                                    SGX535_TEXEL_U8,
                                    SGX535_TEXEL_U8,
                                    SGX535_TEXEL_U8U8},
                         bytes[] = {4, 2, 2, 2, 1, 1, 2};
    static const struct sgx535_texture_sampler nearest = {
        .wrap = {SGX535_WRAP_CLAMP_TO_EDGE, SGX535_WRAP_CLAMP_TO_EDGE}};
    uint32_t w = texture_width, h = height, left = 0;
    *out = (struct poulsback_frame_background){.sampled = true};
    if (!target->twiddled && target->format == POULSBACK_FRAME_TARGET_B8G8R8A8) {
        const uint32_t pitch = poulsback_frame_load_pitch(w, h);
        left = target->column;
        /* the sampler reads whole groups of 32 texels, which a target clipped at its last pixel
         * does not hold; a frame narrower than the rows reads its own of the last row */
        if (!pitch || width > w || left > w - width || target->stride != pitch ||
            (uint64_t)pitch * (h - 1u) + (((left + width + 31u) & ~31u) - left) * 4u > target->size)
            return false;
        core->background_rows(target->gpu_va - left * 4u, w, h, &out->texture);
    } else {
        const uint32_t b = bytes[target->format];
        struct sgx535_texture_layout layout;
        w = target->twiddled && target->level_width ? target->level_width : width;
        h = target->twiddled && target->level_height ? target->level_height : height;
        if (!target->twiddled && ((w + 31u) & ~31u) * b != target->stride) {
            w = target->stride / b;
            if (target->stride % b || w % 32u)
                return false;
        }
        if ((target->twiddled && w != h) ||
            core->texture_layout(&layout, SGX535_TEXTURE_2D, texel[target->format], w, h, 1, 0,
                                 !target->twiddled) != SGX535_TEXTURE_OK ||
            layout.level_pitch[0] != (target->twiddled ? 0u : target->stride) ||
            (b == 1u && !layout.chan_replicate) ||
            core->texture_words(&layout, &nearest, &(struct sgx535_texture_view){0},
                                (uint32_t)target->gpu_va, &out->texture) != SGX535_TEXTURE_OK)
            return false;
    }
    out->uv[0] = (float)left / (float)w;
    out->uv[1] = (float)(left + width) / (float)w;
    out->uv[3] = (float)height / (float)h;
    return true;
}
/* TARGET, which the background samples while the job writes it, has 32-bit addresses and shares no
 * handle or byte with the buffers that hold the background. */
static bool target_apart(const struct poulsback_frame_buffer *target,
                         const struct poulsback_frame_bo *code,
                         const struct poulsback_frame_bo *pds,
                         const struct poulsback_frame_bo *object)
{
    const struct poulsback_frame_bo *const own[] = {code, pds, object};
    const uint64_t limit = UINT64_C(1) << 32;
    if (!target->handle || target->gpu_va >= limit || target->size > limit - target->gpu_va)
        return false;
    for (unsigned i = 0; i < 3; i++)
        if (target->handle == own[i]->handle || (target->gpu_va < own[i]->gpu_va + own[i]->size &&
                                                 own[i]->gpu_va < target->gpu_va + target->size))
            return false;
    return true;
}
/* Where the background's PDS programs lie, after the last of the draws'. */
static uint32_t background_pds_at(const struct poulsback_frame_writer *w)
{
    return POULSBACK_FRAME_GPU_PDS + align(w->gpu_pds_bytes, 32);
}
/* JOB's background: the frame's one sampled draw (RASTER_ONLY), a loading frame's target, or the
 * captured clear colour. */
static int job_background(struct poulsback_frame_writer *w,
                          const struct poulsback_frame_buffer *target,
                          const struct poulsback_frame_job *job, bool raster_only,
                          uint32_t texture_width)
{
    const uint32_t pds_at = background_pds_at(w);
    const struct poulsback_frame_bo *code = &w->background_code, *object = &w->background_object;
    struct poulsback_frame_background b = {.colour = w->clear_argb};
    if (raster_only) {
        b.sampled = true;
        b.texture = w->sample.words;
        memcpy(b.uv, w->sample.uv, sizeof(b.uv));
        POULSBACK_TRACE("frame: raster-only %ux%u, texture %08x\n", job->width, job->height,
                        b.texture.word[2]);
    } else if (w->load_object) {
        code = w->load_code, object = w->load_object;
        if (target->twiddled || target->format != POULSBACK_FRAME_TARGET_B8G8R8A8 ||
            !target_background(w->core, target, job->width, job->height, texture_width, &b) ||
            !target_apart(target, code, &w->pds, object))
            return POULSBACK_REFUSED(-EOPNOTSUPP);
        POULSBACK_TRACE("frame: sampled background BO %u, target BO %u, %u draws\n", object->handle,
                        target->handle, w->draw_count);
    }
    return w->core->background(&w->fs->words, &b, job->width, job->height, code,
                               b.sampled ? 0 : constant_code_at(b.colour), &w->pds, pds_at, object)
               ? 0
               : POULSBACK_REFUSED(-EOPNOTSUPP);
}
/* SUBMIT's continuation (docs/internals/mesa/frames.md#what-the-writer-builds): a loading frame's
 * own background, at OBJECT_BO of the list, else the target sampled in the continuation buffers. A
 * target that no texture samples, or a background that cannot be bound, leaves none, and the kernel
 * then cannot split the scene. */
static int continuation(struct poulsback_frame_job *job, struct poulsback_frame_writer *w,
                        const struct poulsback_frame_buffer *target, uint32_t object_bo,
                        uint32_t texture_width)
{
    const uint32_t pds_at = background_pds_at(w) + BACKGROUND_PDS_SECOND;
    struct poulsback_frame_background b;
    if (w->load_object) {
        job->continuation = object_bo | SGX535_FRAME_BACKGROUND_TAG;
        return 0;
    }
    if (!w->cont_object ||
        !target_background(w->core, target, job->width, job->height, texture_width, &b) ||
        !target_apart(target, w->cont_code, &w->pds, w->cont_object) ||
        !w->core->background(&w->fs->words, &b, job->width, job->height, w->cont_code, 0, &w->pds,
                             pds_at, w->cont_object))
        return 0;
    job->bos[job->bo_count++] = (struct poulsback_submit_bo){w->cont_code->handle, 0};
    job->bos[job->bo_count++] = (struct poulsback_submit_bo){w->cont_object->handle, 0};
    job->continuation = job->bo_count | SGX535_FRAME_BACKGROUND_TAG;
    return 0;
}

static uint32_t level_width(const struct state *fs, const struct poulsback_frame_buffer *target)
{
    return target->level_width ? target->level_width : fs->width;
}
static uint32_t level_height(const struct state *fs, const struct poulsback_frame_buffer *target)
{
    return target->level_height ? target->level_height : fs->height;
}

/* The bytes of a stencil plane beside DEPTH's rows. */
static uint64_t stencil_bytes(const struct state *fs, const struct poulsback_frame_buffer *depth)
{
    const uint32_t pitch = depth->stride ? depth->stride / 4u : fs->width;
    return poulsback_frame_depth_bytes(pitch, fs->height) / 4u;
}

/* Whether a frame of FS ends into TARGET (BYTES a pixel) and DEPTH; *MIXED_PITCH: the attachments'
 * pitch is not the frame's own; *MIP_TAIL: packed sub-tile colour writes, which use one tile. The
 * linear BGRA8 PBE clips at the last visible pixel, excluding final row padding. A 16-bit form
 * keeps whole pixel-pair rows; twiddled writes cover the selected level's pixels, the frame at most
 * that level (a packed sub-tile level exactly). */
static bool end_fits(const struct state *fs, const struct poulsback_frame_buffer *target,
                     const struct poulsback_frame_buffer *depth, uint32_t bytes, bool *mixed_pitch,
                     bool *mip_tail)
{
    const bool linear = !target->twiddled && target->format == POULSBACK_FRAME_TARGET_B8G8R8A8;
    const bool linear_pitch =
        target->stride >= fs->width * bytes && !(target->stride & 127u) && target->stride <= 8192u;
    const uint32_t width = level_width(fs, target), height = level_height(fs, target);
    /* A depthless frame, a region or a box of wider rows, needs only the colour's pitch, the PBE's
     * LINESTRIDE. A depth attachment keeps its own at the ZLS, under any colour form. */
    *mixed_pitch = fs->no_depth && !depth->stride
                       ? linear && linear_pitch && target->stride != fs->stride
                       : depth->stride && depth->stride >= fs->width * 4u &&
                             !(depth->stride & 127u) && depth->stride <= 8192u &&
                             (uint64_t)depth->stride * ((fs->height + 31u) & ~31u) <= depth->size &&
                             (!linear || linear_pitch);
    *mip_tail = target->twiddled && target->format < POULSBACK_FRAME_TARGET_A8 && width &&
                width <= 8 && height == width;
    /* The MONO forms are stride rows only; LINESTRIDE (10 bits of pixel pairs less one) reaches
     * 2048 pixels at most. */
    return !(target->gpu_va & 3u) && target->gpu_va <= UINT32_MAX &&
           !(target->twiddled && target->format >= POULSBACK_FRAME_TARGET_A8) &&
           (target->twiddled || target->stride / bytes <= 2048u) &&
           !(target->twiddled
                 ? (!*mip_tail && (width < 16 || height < 16)) ||
                       (*mip_tail && (fs->width != width || fs->height != height)) ||
                       (width & (width - 1)) || (height & (height - 1)) || fs->width > width ||
                       fs->height > height || (uint64_t)width * height * bytes > target->size
             : target->format
                 ? !target->stride || target->stride % (2u * bytes) ||
                       target->stride < fs->width * bytes ||
                       (uint64_t)target->stride * fs->height > target->size
                 : (!*mixed_pitch && target->stride != fs->stride) ||
                       (uint64_t)(fs->height - 1u) * target->stride + (uint64_t)fs->width * bytes >
                           target->size) &&
           depth->size >= page_up(poulsback_frame_depth_bytes(fs->width, fs->height)) &&
           !(depth->stencil_at & 15u) &&
           (!depth->stencil_at || (depth->stencil_at >= 4u * stencil_bytes(fs, depth) &&
                                   depth->stencil_at + stencil_bytes(fs, depth) <= depth->size)) &&
           (!depth->stride || *mixed_pitch);
}

/* Frees FS, a region frame state whose groups or arenas are full: the next build starts from a
 * fresh one, without the wait state_reset_kinds needs (state_evict's rule). */
static void region_state_drop(struct poulsback_frame_writer *w, struct state *fs)
{
    for (unsigned i = 0; i < STATES; i++)
        if (w->states[i] == fs) {
            state_free(w, fs);
            w->states[i] = NULL;
        }
}
/* The open frame's groups under a frame state of WIDTH x HEIGHT, one per draw in w->region and the
 * state in *OUT. Builds caches only: the draws keep their groups. */
static int region_build(struct poulsback_frame_writer *w, uint32_t width, uint32_t height,
                        struct state **out)
{
    struct poulsback_frame_shape shape;
    struct state *fs = NULL;
    int ret = 0;
    for (unsigned attempt = 0; attempt < 2; attempt++) {
        if (fs)
            region_state_drop(w, fs);
        shape = w->draws[0].g->shape;
        shape.width = width, shape.height = height;
        ret = poulsback_frame_state_get(w, &shape, &fs);
        if (ret)
            return ret;
        for (uint32_t i = 0; !ret && i < w->draw_count; i++) {
            const struct group *g = w->draws[i].g;
            if (i && g == w->draws[i - 1u].g) {
                w->region[i] = w->region[i - 1u];
                continue;
            }
            shape = g->shape;
            shape.width = width, shape.height = height;
            ret = poulsback_frame_group_get(fs, &shape, &w->region[i]);
        }
        if (!ret && !fs->built)
            ret = state_build(w, fs, w->region[0]->inputs);
        for (uint32_t i = 0; !ret && i < w->draw_count; i++)
            if (!w->region[i]->built)
                ret = kind_build(w, fs, w->region[i]);
        if (ret != POULSBACK_PREPARE_NO_FIT && ret != -ENOSPC)
            break;
    }
    *out = fs;
    return ret > 0 ? -ENOSPC : ret;
}
/* The CPU draws' positions (W 1) in a region frame of WIDTH x HEIGHT at the window's origin: each
 * moves to the region's viewport and keeps its window pixel. WRITE false only checks. */
static bool region_vertices(struct poulsback_frame_writer *w, uint32_t width, uint32_t height,
                            bool write)
{
    const float sx = (float)w->fs->width / (float)width, sy = (float)w->fs->height / (float)height;
    for (uint32_t i = 0; i < w->draw_count; i++) {
        const struct draw *d = &w->draws[i];
        for (uint32_t k = 0; !d->gpu && k < d->count; k++) {
            uint8_t *v = w->vertices.map + d->offset + (size_t)k * 16u;
            float p[4];
            memcpy(p, v, sizeof(p));
            if (p[3] != 1.0f)
                return false;
            if (!write)
                continue;
            p[0] = (p[0] + 1.0f) * sx - 1.0f;
            p[1] = (p[1] - 1.0f) * sy + 1.0f;
            memcpy(v, p, 8);
        }
    }
    return true;
}
/* The first tile, *X and *Y, of a depthless region frame of
 * WIDTH x HEIGHT whose region starts at pixel (X0, Y0), a whole tile. The raster's DPM
 * deallocation frees a macrotile's parameter pages as the ISP renders it, and on the GMA 500 a
 * box that missed a macrotile left its pages allocated. So the box starts no later than the last
 * tile before the macrotile split on each axis (sgx535_engine121_macrotile_tiles) and reaches every
 * macrotile; the last holds its far corner. */
static void region_first_tile(uint32_t width, uint32_t height, uint32_t x0, uint32_t y0,
                              uint32_t *x, uint32_t *y)
{
    const uint32_t mx = sgx535_engine121_macrotile_tiles((width + 15u) / 16u);
    const uint32_t my = sgx535_engine121_macrotile_tiles((height + 15u) / 16u);
    *x = x0 / 16u < mx ? x0 / 16u : mx - 1u;
    *y = y0 / 16u < my ? y0 / 16u : my - 1u;
}
/* The open frame as a frame of TARGET's region: at the window's origin to the region's far corner,
 * so every vertex keeps the window's position and the ISP's clamp range
 * (docs/internals/mesa/frames.md#how-the-writer-renders-a-region). *REGION_DEPTH is the depth at
 * the attachment's pitch, or a depthless frame's scratch as it is; *REGION_TARGET is TARGET at its
 * base. 0 once the draws take the region's groups and w->fs its state; else nothing changed and the
 * frame ends at its whole extent. */
static int region_frame(struct poulsback_frame_writer *w,
                        const struct poulsback_frame_buffer *target,
                        const struct poulsback_frame_buffer *depth, uint32_t bytes,
                        struct poulsback_frame_buffer *region_depth,
                        struct poulsback_frame_buffer *region_target)
{
    const struct state *window = w->fs;
    const uint32_t x0 = target->region_x, y0 = target->region_y;
    struct state *fs;
    bool mixed_pitch, mip_tail;
    if (!target->region_height || (x0 | y0) & 15u || target->region_width > window->width ||
        target->region_height > window->height || x0 > window->width - target->region_width ||
        y0 > window->height - target->region_height || depth->stride)
        return -EINVAL;
    const uint32_t width = x0 + target->region_width, height = y0 + target->region_height;
    /* a region to the window's far corner is the window's frame with a later first tile */
    if (width == window->width && height == window->height) {
        *region_depth = *depth, *region_target = *target;
        return x0 || y0 ? 0 : -EINVAL;
    }
    /* A different region state may already own more arena chunks than the window.
     * Keep the whole frame when its BO list relies on the window's smaller set. */
    if (w->extra_count > POULSBACK_FRAME_EXTRA_BOS)
        return -EINVAL;
    /* The sampled object the job binds samples the window's texture, whose pitch comes from the
     * window's logical width (poulsback_frame_load_pitch): a region it would not sample at
     * the target's pitch ends whole, before anything changes. */
    if ((w->load_object || w->cont_object) &&
        poulsback_frame_load_pitch(window->width, height) != target->stride)
        return -EOPNOTSUPP;
    int ret = region_build(w, width, height, &fs);
    if (ret)
        return ret;
    *region_depth = *depth;
    if (!window->no_depth)
        region_depth->stride = ((window->width + 31u) & ~31u) * 4u;
    *region_target = *target;
    /* a depthless region as wide as the window has the window's pitch already */
    if (!end_fits(fs, region_target, region_depth, bytes, &mixed_pitch, &mip_tail) ||
        (!mixed_pitch && !(window->no_depth && target->stride == fs->stride)) ||
        !region_vertices(w, width, height, false))
        return -EINVAL;
    region_vertices(w, width, height, true);
    for (uint32_t i = 0; i < w->draw_count; i++)
        w->draws[i].g = w->region[i];
    w->fs = fs;
    return 0;
}

/* Writes the end of the tiles of DESC's job, whose program goes into CODE of the job's list, its
 * registers, and what the kernel is told of DESC. */
static int job_words(struct poulsback_frame_writer *w, const struct state *fs,
                     const struct poulsback_frame_desc *desc,
                     const struct sgx535_frame_places *places,
                     const struct poulsback_frame_bo *code, struct poulsback_frame_job *job)
{
    if (!w->core->tile_end(&fs->words, desc, &w->pds, places->event_at, code) ||
        !w->core->registers(desc, places, job))
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    job->width = desc->width;
    job->height = desc->height;
    job->zs_pitch = desc->zs.pitch;
    job->raster_only = desc->raster_only;
    job->continuation = 0;
    return 0;
}

int poulsback_frame_end(struct poulsback_frame_writer *w,
                        const struct poulsback_frame_buffer *target,
                        const struct poulsback_frame_buffer *depth, struct poulsback_frame_job *job)
{
    struct poulsback_frame_buffer region_depth, region_target;
    uint8_t *ta;
    uint32_t header[SGX_FRAME_HEADER_WORDS], end[SGX_FRAME_END_WORDS];
    uint32_t event_at, ta_at, ta_bytes, n = 0, object_bo = 0, objects = 0;
    static const uint8_t pixel[] = {4, 2, 2, 2, 1, 1, 2};
    const uint32_t bytes = pixel[target->format];
    bool mixed_pitch, mip_tail;
    int ret = 0;
    if (POULSBACK_SELFCHECK && !w->open)
        return POULSBACK_REFUSED(-EINVAL);
    w->open = false;
    if (!w->fs || !w->draw_count)
        return POULSBACK_REFUSED(-EINVAL);
    if (w->extra_count > frame_extra_limit(w))
        return POULSBACK_REFUSED(-EPROTO);
    /* the unregioned frame's logical width, the sampled texture's */
    uint32_t texture_width = w->fs->width;
    /* a region is asked only for a stride BGRA8 target, outside a depth chain */
    if (POULSBACK_SELFCHECK && target->region_width &&
        (chain_of(depth) || target->twiddled || target->format != POULSBACK_FRAME_TARGET_B8G8R8A8))
        return POULSBACK_REFUSED(-EINVAL);
    /* the frame's one sampled draw over a cleared, depthless frame of the target's whole extent
     * ends raster-only */
    const char *kept = !w->sampled            ? NULL
                       : w->draw_count != 1   ? "more draws"
                       : w->load              ? "a load"
                       : !w->fs->no_depth     ? "depth"
                       : target->region_width ? "a region"
                       : chain_of(depth)      ? "a chain"
                                              : NULL;
    const bool sampled = w->sampled && !kept;
    if (kept)
        POULSBACK_TRACE("frame: sampled draw kept on the TA path, %s\n", kept);
    /* A region that the frame does not admit ends at the whole extent (the caller counts it). */
    uint32_t tile_x = 0, tile_y = 0, region_x = 0, region_y = 0;
    if (target->region_width && w->core->terminate &&
        !region_frame(w, target, depth, bytes, &region_depth, &region_target)) {
        region_x = target->region_x, region_y = target->region_y;
        depth = &region_depth, target = &region_target;
    }
    struct state *fs = w->fs;
    if (fs->no_depth && (region_x || region_y))
        region_first_tile(fs->width, fs->height, region_x, region_y, &tile_x, &tile_y);
    if (!chain_valid(w, target, depth) ||
        !end_fits(fs, target, depth, bytes, &mixed_pitch, &mip_tail))
        return POULSBACK_REFUSED(-EINVAL);
    /* a colour wider than its frame, under a depth's own pitch or without depth, is a texture of its
     * rows' width, of which the job reads the left fs->width texels */
    if (target != &region_target && (depth->stride || !target->region_width) &&
        target->stride != fs->stride)
        texture_width = target->stride / 4u;
    for (uint32_t i = 0; i < w->draw_count; i++)
        objects += !w->draws[i].gpu;
    event_at = objects * VERTEX_PDS_DRAW;
    ta_at = event_at + SGX_FRAME_EVENT_BYTES;
    const struct poulsback_frame_depth_chain *chain = chain_of(depth);
    const bool load_depth =
        w->load && !fs->no_depth && (!depth->no_depth_load || (chain && chain->load_scratch));
    /* A render with depth that does not load it starts with the depth clear, a fullscreen object at
     * depth one. Assumed: the background object leaves depth uninitialised. It needs no mask
     * object: the background object's MASK bit already sets the mask, and the clear covers every
     * tile, so no tile is empty. Every other frame starts with the mask entry: the clear would
     * overwrite a loaded depth, and nothing in a frame without depth compares depth
     * (docs/internals/mesa/frames.md#stream-start). */
    const bool depth_clear = !fs->no_depth && !load_depth;
    const uint32_t header_bytes = 4u * w->core->header_words, end_bytes = 4u * w->core->end_words;
    ta_bytes = header_bytes + end_bytes + w->after_points_bytes;
    for (uint32_t i = 0; i < w->draw_count; i++)
        ta_bytes += draw_ta_bytes(w->core, &w->draws[i]);
    if (ta_at + ta_bytes > POULSBACK_FRAME_GPU_PDS || POULSBACK_FRAME_GPU_PDS > w->pds.size)
        return POULSBACK_REFUSED(-E2BIG);
    /* The terminate copy goes after the stream when the TA window left it room; else the frame
     * renders every tile from the origin. */
    const uint32_t term_at = align(ta_at + ta_bytes, 32);
    if ((tile_x || tile_y) && term_at + TASK_PDS_BYTES + 8u > POULSBACK_FRAME_GPU_PDS) {
        POULSBACK_TRACE("frame: region renders from the origin, no room for its terminate\n");
        tile_x = tile_y = 0;
    }
    /* in order: the slot is write-combined */
    ta = w->pds.map + ta_at;
    w->core->open(&fs->words, depth_clear, w->load_object != NULL, &w->pds, background_pds_at(w),
                  header);
    memcpy(ta, header, header_bytes);
    ta_bytes = header_bytes;
    objects = 0;
    for (uint32_t i = 0; i < w->draw_count; i++) {
        const struct draw *d = &w->draws[i];
        const struct sgx535_frame_kind *kind = &d->g->kind;
        if (!d->kept || d->kept == AFTER_POINTS) {
            if (d->kept) {
                memcpy(ta + ta_bytes, fs->words.after_points, 4u * w->core->after_points_words);
                ta_bytes += 4u * w->core->after_points_words;
            }
            memcpy(ta + ta_bytes, kind->entry, TA_STATE);
            ta_bytes += TA_STATE;
        }
        if (d->kept != KEPT_STATE) {
            memcpy(ta + ta_bytes, d->state.word, own_state_bytes(d));
            ta_bytes += own_state_bytes(d);
        }
        if (d->gpu) {
            memcpy(ta + ta_bytes, d->tail, sizeof(d->tail));
            ta_bytes += 4u * d->tail_words;
        } else {
            const uint32_t pds_at = VERTEX_PDS_DRAW * objects++;
            uint32_t program[SGX535_FRAME_VERTEX_PDS_WORDS], list[SGX_FRAME_CPU_LIST_WORDS];
            w->core->cpu_draw(&fs->words, kind, d->count, w->vertices.gpu_va + d->offset,
                              w->indices.gpu_va, w->pds.gpu_va + pds_at, program, list);
            memcpy(w->pds.map + pds_at, program, sizeof(program));
            memcpy(ta + ta_bytes, list, 4u * w->core->cpu_list_words);
            ta_bytes += 4u * w->core->cpu_list_words;
        }
    }
    if (tile_x || tile_y)
        w->core->terminate(&fs->words, fs->width, fs->height, tile_x, tile_y, &w->pds, term_at,
                           term_at + TASK_PDS_BYTES, end);
    else
        memcpy(end, fs->words.end, end_bytes);
    memcpy(ta + ta_bytes, end, end_bytes);
    job->stream_bytes = w->vertex_bytes;
    job->bos[n++] = (struct poulsback_submit_bo){w->pds.handle, 0};
    job->bos[n++] = (struct poulsback_submit_bo){w->vertices.handle, 0};
    for (unsigned i = 0; i < SGX535_FRAME_MEMORIES; i++)
        job->bos[n++] = (struct poulsback_submit_bo){fs->bo[i].handle, 0};
    job->bos[n++] = (struct poulsback_submit_bo){w->indices.handle, 0};
    for (unsigned i = 0; i < ARENAS; i++)
        for (uint32_t c = 0; c < fs->arena[i].count; c++)
            job->bos[n++] = (struct poulsback_submit_bo){fs->arena[i].bo[c].handle, 0};
    for (uint32_t c = 0; c < w->program_chunks; c++)
        job->bos[n++] = (struct poulsback_submit_bo){w->program[c].handle, 0};
    /* the target and depth are listed once, as written, though a load draw samples the target (the
     * kernel refuses a BO listed twice) */
    for (uint32_t c = 0; c < w->extra_count; c++)
        if (w->extra[c] != depth->handle && w->extra[c] != target->handle)
            job->bos[n++] = (struct poulsback_submit_bo){w->extra[c], 0};
    const struct poulsback_frame_bo *background_code =
        w->load_object ? w->load_code : &w->background_code;
    const struct poulsback_frame_bo *background_object =
        w->load_object ? w->load_object : &w->background_object;
    job->bos[n++] = (struct poulsback_submit_bo){background_code->handle, 0};
    job->bos[n++] = (struct poulsback_submit_bo){background_object->handle, 0};
    object_bo = n;
    job->bos[n++] = (struct poulsback_submit_bo){depth->handle, POULSBACK_SUBMIT_BO_WRITE};
    const uint32_t depth_bo = n;
    job->bos[n++] = (struct poulsback_submit_bo){target->handle, POULSBACK_SUBMIT_BO_WRITE};
    /* A split chain's scratch is written only when the job stores it. */
    if (chain)
        job->bos[n++] = (struct poulsback_submit_bo){
            chain->scratch_handle, chain->store_scratch ? POULSBACK_SUBMIT_BO_WRITE : 0};
    job->bo_count = n;
    /* A frame without depth loads its colour only (ZLS load bits only with a depth/stencil buffer,
     * as EMGD's GL does). A job stores nothing when its planes are discarded, absent, or loaded
     * from the buffer it stores them to and unwritten
     * (docs/internals/mesa/frames.md#unchanged-depth), and only with NOSTORE_SPLIT: a kernel
     * without it would HOLD such a job's second out of memory. No forced load meets an empty tile
     * with PROCESSEMPTY clear: a loading job keeps its mask entry. */
    const bool zs_unchanged = load_depth && !chain && !w->use.zs_written;
    const bool zs_skip =
        depth->nostore_split && (depth->no_depth_store || zs_unchanged || fs->no_depth);
    const struct poulsback_frame_desc desc = {
        .width = fs->width,
        .height = fs->height,
        .raster_only = sampled,
        .offset = {w->offset[0], w->offset[1], w->offset[2]},
        .sampled = sampled || w->load_object,
        .target = {.address = target->gpu_va,
                   .format = target->format,
                   .row = target->twiddled ? level_width(fs, target) : target->stride / bytes,
                   .twiddled = target->twiddled,
                   .tail = mip_tail,
                   .width = level_width(fs, target),
                   .height = level_height(fs, target)},
        .zs = {.pitch = align(depth->stride ? depth->stride / 4u : fs->width, 32),
               .load = load_depth,
               .store = !zs_skip,
               .store_untouched = !tile_x && !tile_y,
               .tiled = depth->tiled,
               .load_scratch = chain && chain->load_scratch,
               .store_scratch = chain && chain->store_scratch,
               .scratch_stencil = chain && chain->stencil,
               .bo = depth_bo,
               .scratch_bo = n,
               .stencil_at = depth->stencil_at,
               .scratch_stencil_at = chain ? (uint32_t)chain_bytes(chain, false) : 0u}};
    const struct sgx535_frame_places places = {
        .pds = 1u + JOB_SLOT_PDS, .stream_at = ta_at, .event_at = event_at, .object = object_bo};
    ret = job_words(w, fs, &desc, &places, background_code, job);
    if (ret)
        return ret;
    if (mip_tail && w->load)
        POULSBACK_TRACE("frame: loaded sub-tile %ux%u target BO %u\n", fs->width, fs->height,
                        target->handle);
    job->ta_samples = w->ta_samples && !sampled;
    ret = job_background(w, target, job, sampled, texture_width);
    if (!ret && !sampled)
        ret = continuation(job, w, target, object_bo, texture_width);
    if (ret)
        return ret;
    fs->last_use = ++w->frames;
    return 0;
}

uint32_t poulsback_frame_state_builds(const struct poulsback_frame_writer *w)
{
    return w->state_builds;
}

/* Where a copy's words lie in the slot's PDS buffer: what the end of a tile runs and the background's
 * programs. */
enum { COPY_EVENT = 0, COPY_BACKGROUND = 192 };
_Static_assert(COPY_EVENT + SGX_FRAME_EVENT_BYTES <= COPY_BACKGROUND, "a copy's words");

/* The columns before a copy that its job renders, too: a target that begins at a multiple of 64 bytes
 * takes less time, and the target's words keep these columns as they are. They lie in the target's
 * buffer, which begins with a page. */
static uint32_t copy_left(const struct poulsback_frame_buffer *target)
{
    return (uint32_t)(target->gpu_va & 63u) / 4u;
}

/* The bytes from a target's first pixel to its last fit its buffer, and the PBE takes its rows. */
static bool copy_fits(const struct poulsback_frame_copy *c,
                      const struct poulsback_frame_buffer *target)
{
    const uint64_t row = (uint64_t)c->width * 4u;
    return c->source && c->width && c->height && c->width <= 2048u - copy_left(target) &&
           c->height <= 2048u && !target->twiddled &&
           target->format == POULSBACK_FRAME_TARGET_B8G8R8A8 && target->handle && target->gpu_va &&
           !(target->gpu_va & 3u) && !(target->stride & 127u) && target->stride >= row &&
           target->stride <= 8192u && target->size <= UINT32_MAX &&
           target->gpu_va + target->size - 1u <= UINT32_MAX &&
           (uint64_t)target->stride * (c->height - 1u) + row <= target->size;
}

int poulsback_frame_end_copy(struct poulsback_frame_writer *w, const struct poulsback_frame_copy *c,
                             const struct poulsback_frame_buffer *target,
                             struct poulsback_frame_job *job)
{
    /* The end of a tile is the same program for a frame of every size: the smallest's, which stays
     * in use. */
    static const struct poulsback_frame_shape smallest = {
        .width = 32, .height = 32, .no_depth = true};
    struct poulsback_frame_background b = {.sampled = true, .texture = c->sample.words};
    uint32_t n = 0;
    struct state *fs;
    const bool empty = w->open && !w->draw_count && !w->fs;
    w->open = false;
    if (!empty || !copy_fits(c, target))
        return POULSBACK_REFUSED(-EINVAL);
    if (c->order && !w->core->orders_tiles)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    int ret = poulsback_frame_state_get(w, &smallest, &fs);
    if (!ret && !fs->built)
        ret = state_build(w, fs, false);
    if (ret)
        return ret;
    memcpy(b.uv, c->sample.uv, sizeof(b.uv));
    const uint32_t left = copy_left(target), width = c->width + left;
    /* the texture's place at the render's left edge */
    b.uv[0] -= (b.uv[1] - b.uv[0]) * (float)left / (float)c->width;
    if (!w->core->background(&fs->words, &b, width, c->height, &w->background_code, 0, &w->pds,
                             COPY_BACKGROUND, &w->background_object))
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    /* no depth: its registers name no buffer */
    const struct poulsback_frame_desc desc = {.width = width,
                                              .height = c->height,
                                              .raster_only = true,
                                              .order = c->order,
                                              .sampled = true,
                                              .target = {.address = target->gpu_va - left * 4u,
                                                         .row = target->stride / 4u,
                                                         .width = width,
                                                         .height = c->height,
                                                         .left = left},
                                              .zs = {.pitch = align(width, 32)}};
    job->bos[n++] = (struct poulsback_submit_bo){w->pds.handle, 0};
    job->bos[n++] = (struct poulsback_submit_bo){fs->bo[SGX535_FRAME_FRAGMENT_CODE].handle, 0};
    if (fs->words.no_constants) /* the background runs this program of the state's */
        job->bos[n++] = (struct poulsback_submit_bo){fs->bo[SGX535_FRAME_PDS].handle, 0};
    job->bos[n++] = (struct poulsback_submit_bo){w->background_code.handle, 0};
    job->bos[n++] = (struct poulsback_submit_bo){w->background_object.handle, 0};
    const struct sgx535_frame_places places = {
        .pds = 1u + JOB_SLOT_PDS, .event_at = COPY_EVENT, .object = n};
    ret = job_words(w, fs, &desc, &places, &w->background_code, job);
    if (ret)
        return ret;
    job->bos[n++] = (struct poulsback_submit_bo){target->handle, POULSBACK_SUBMIT_BO_WRITE};
    /* one buffer is listed once, as written */
    if (c->source != target->handle)
        job->bos[n++] = (struct poulsback_submit_bo){c->source, 0};
    job->bo_count = n;
    job->stream_bytes = 0;
    job->ta_samples = false;
    fs->last_use = ++w->frames;
    return 0;
}

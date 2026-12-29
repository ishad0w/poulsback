// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_frame.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_refuse.h"
#include "sgx535_engine121.h"
#include "sgx535_isp_words.h"
#include "sgx535_mesh.h"
#include "sgx535_texture_words.h"
#include "sgx535_vertex.h"
#include "sgx535_zls.h"
#include "sgx535_background_internal.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "poulsback_frame_private.h"
#include "sgx535_bytes.h"

static const uint32_t fs_class[FS_BOS] = {POULSBACK_BO_CLASS_PDS, POULSBACK_BO_CLASS_CODE,
                                          POULSBACK_BO_CLASS_CODE, POULSBACK_BO_CLASS_GENERAL};
static const uint32_t arena_class[ARENAS] = {POULSBACK_BO_CLASS_PDS, POULSBACK_BO_CLASS_CODE,
                                             POULSBACK_BO_CLASS_CODE};
static const uint32_t arena_chunk[ARENAS] = {65536u, ARENA_CODE_CHUNK, ARENA_CODE_CHUNK};
/* A code arena's first chunk is CODE_FIRST_CHUNK. */
static uint32_t arena_bytes(unsigned which, uint32_t chunk)
{
    return which == ARENA_PDS ? arena_chunk[which] : code_chunk_bytes(chunk, arena_chunk[which]);
}
static uint32_t arena_chunks(unsigned which)
{
    return which == ARENA_PDS ? ARENA_PDS_CHUNKS : ARENA_CHUNKS;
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

/* Every scalar of a shape: its identity apart from the uniform words. */
static void shape_key(const poulsback_frame_shape *s, uint32_t key[SHAPE_KEY])
{
    const struct sgx535_window_mesh_request *m = &s->scene.foreground;
    uint32_t n = 0;
#define K(x) key[n++] = (x)
    K(s->version), K(s->format), K(s->no_depth), K(s->reserved);
    K(s->scene.version);
    K(s->scene.reserved[0]), K(s->scene.reserved[1]);
    K(m->version), K(m->profile), K(m->core_id), K(m->revision), K(m->width), K(m->height);
    K(m->order), K(m->interpolation), K(m->uniform_word_count);
    K(m->reserved[0]), K(m->reserved[1]), K(m->reserved[2]), K(m->cull);
#undef K
}
static bool group_is(const struct group *g, const poulsback_frame_shape *s,
                     const uint32_t key[SHAPE_KEY])
{
    const struct sgx535_window_mesh_request *m = &s->scene.foreground;
    return !memcmp(g->key, key, sizeof(g->key)) &&
           (!m->uniform_word_count ||
            !memcmp(g->uniforms, m->uniforms, m->uniform_word_count * 4u));
}

static void state_bo_free(struct poulsback_frame_writer *w, uint32_t bo_class,
                          struct poulsback_frame_bo *bo)
{
    if (bo_class == POULSBACK_BO_CLASS_CODE)
        w->state_code -= bo->size;
    w->ops.free(w->ops.data, bo);
}
static void state_free(struct poulsback_frame_writer *w, struct state *fs)
{
    if (!fs)
        return;
    for (uint32_t i = 0; i < fs->group_count; i++)
        free(fs->groups[i]);
    for (unsigned i = 0; i < FS_BOS; i++)
        if (fs->bo[i].handle)
            state_bo_free(w, fs_class[i], &fs->bo[i]);
    for (unsigned i = 0; i < ARENAS; i++) {
        struct arena *a = &fs->arena[i];
        for (uint32_t k = 0; k < a->count; k++)
            state_bo_free(w, arena_class[i], &a->bo[k]);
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
/* A BO of BO_CLASS for state KEEP: a CODE one first evicts other states while the states' CODE
 * would pass STATE_CODE_BYTES. */
static int state_alloc(struct poulsback_frame_writer *w, const struct state *keep,
                       uint32_t bo_class, uint64_t bytes, struct poulsback_frame_bo *bo)
{
    while (bo_class == POULSBACK_BO_CLASS_CODE && w->state_code + bytes > STATE_CODE_BYTES &&
           state_evict(w, keep))
        ;
    const int ret = w->ops.alloc(w->ops.data, bo_class, bytes, bo);
    if (!ret && bo_class == POULSBACK_BO_CLASS_CODE)
        w->state_code += bo->size;
    return ret;
}
/* Drops every template of FS, once no job reads them, and refills its arenas from their first
 * chunk. */
static int state_reset_templates(struct poulsback_frame_writer *w, struct state *fs)
{
    int ret = w->ops.idle(w->ops.data);
    if (ret)
        return ret;
    for (uint32_t i = 0; i < fs->group_count; i++)
        fs->groups[i]->t.built = false;
    for (unsigned i = 0; i < ARENAS; i++)
        fs->arena[i].current = fs->arena[i].used = 0;
    return 0;
}

static bool state_is(const struct state *fs, const poulsback_frame_shape *s)
{
    const struct sgx535_window_mesh_request *m = &s->scene.foreground;
    return fs->width == m->width && fs->height == m->height && fs->no_depth == s->no_depth;
}

/* 0, or a negative errno (an idle failure keeps its own). */
static int poulsback_frame_state_get(struct poulsback_frame_writer *w,
                                     const poulsback_frame_shape *s, struct state **out)
{
    const struct sgx535_window_mesh_request *m = &s->scene.foreground;
    struct state *fs, **slot = NULL;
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
    fs->width = m->width;
    fs->height = m->height;
    fs->no_depth = s->no_depth;
    fs->stride = (m->width * 4u + 127u) & ~127u;
    *slot = fs;
    *out = fs;
    return 0;
}

/* state_reset_templates, and frees the groups: only while no draw names one. */
static int state_drop_groups(struct poulsback_frame_writer *w, struct state *fs)
{
    int ret = state_reset_templates(w, fs);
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
static int poulsback_frame_group_get(struct state *fs, const poulsback_frame_shape *s,
                                     struct group **out)
{
    const struct sgx535_window_mesh_request *m = &s->scene.foreground;
    uint32_t key[SHAPE_KEY];
    struct group *g;
    shape_key(s, key);
    if (fs->last_group && group_is(fs->last_group, s, key)) {
        *out = fs->last_group;
        return 0;
    }
    for (uint32_t i = 0; i < fs->group_count; i++)
        if (group_is(fs->groups[i], s, key)) {
            *out = fs->last_group = fs->groups[i];
            return 0;
        }
    if (m->uniform_word_count > SGX535_FRAGMENT_UNIFORM_WORDS ||
        (m->uniform_word_count && !m->uniforms))
        return -EINVAL;
    if (fs->group_count == GROUPS)
        return POULSBACK_PREPARE_NO_FIT;
    g = calloc(1, sizeof(*g));
    if (!g)
        return -ENOMEM;
    g->shape = *s;
    g->shape.scene.packed_background_argb = 0;
    memcpy(g->key, key, sizeof(g->key));
    if (m->uniform_word_count)
        memcpy(g->uniforms, m->uniforms, m->uniform_word_count * 4u);
    g->shape.scene.foreground.uniforms = m->uniform_word_count ? g->uniforms : NULL;
    g->inputs = m->interpolation != SGX535_WINDOW_MESH_NO_INPUT;
    fs->groups[fs->group_count++] = g;
    *out = fs->last_group = g;
    return 0;
}

/* The group the last prepare resolved for a draw of SHAPE, once; else NULL, and what that prepare
 * reserved is no draw's any more. The frame state is w->fs. */
struct group *poulsback_frame_resolved(struct poulsback_frame_writer *w,
                                       const poulsback_frame_shape *s)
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

static int background_copy(const struct sgx535_background_image *bg,
                           const struct poulsback_frame_bo *code,
                           const struct poulsback_frame_bo *pds,
                           const struct poulsback_frame_bo *object)
{
    for (uint32_t i = 0; i < bg->section_count; i++) {
        const struct sgx535_background_section *s = &bg->sections[i];
        const struct poulsback_frame_bo *bo = s->role == SGX535_BACKGROUND_USE   ? code
                                              : s->role == SGX535_BACKGROUND_PDS ? pds
                                                                                 : object;
        if (s->byte_offset > sizeof(bg->bytes) ||
            s->byte_count > sizeof(bg->bytes) - s->byte_offset ||
            s->resource_offset + (uint64_t)s->byte_count > bo->size)
            return POULSBACK_REFUSED(-EINVAL);
        poulsback_frame_put(bo, s->resource_offset, bg->bytes + s->byte_offset, s->byte_count);
    }
    return 0;
}

/* Where a section lies that is AT bytes into BO, a buffer of kind BUFFER. */
static struct sgx535_scene_place place_at(const struct poulsback_frame_bo *bo, uint32_t at,
                                          uint32_t buffer)
{
    const bool code = buffer == FS_USE_VERTEX || buffer == FS_USE_FRAGMENT;
    return (struct sgx535_scene_place){bo->gpu_va, bo->size, at,
                                       code ? code_bank(bo->gpu_va, buffer == FS_USE_FRAGMENT) : 0};
}
/* Every section's place in FS's buffers. */
static void state_places(const struct state *fs, struct sgx535_scene_place place[SCENE_SECTIONS])
{
    for (unsigned i = 0; i < SCENE_SECTIONS; i++) {
        const struct sgx535_scene_layout l = sgx535_scene_layout(fs->scene.colour, i);
        place[i] = place_at(&fs->bo[l.buffer], l.offset, l.buffer);
    }
}
/* The copies of the event's two PIXELBE messages whose final emit selects SRCSEL 1..3: sideband
 * bits 8:6 are bits 5:3 of that message's high word (sgx535_pixel_event.c), zero in the program
 * itself. They follow the state's own programs in FS_USE_FRAGMENT. */
static bool state_srcsels(struct state *fs)
{
    const struct sgx535_scene_layout l = sgx535_scene_layout(fs->scene.colour, SCENE_CLEAR_USE);
    const uint32_t at = align(l.offset + l.bytes, 16);
    fs->event_pixelbe[0] = fs->scene.event_pds[SCENE_EVENT_PIXELBE];
    for (uint32_t n = 1; n <= EVENT_SRCSELS; n++) {
        const struct sgx535_scene_place place =
            place_at(&fs->bo[FS_USE_FRAGMENT], at + (n - 1u) * 16u, FS_USE_FRAGMENT);
        uint32_t copy[4];
        memcpy(copy, fs->scene.event_use + SCENE_PIXELBE, sizeof(copy));
        copy[3] |= n << 3;
        fs->event_pixelbe[n] = fs->event_pixelbe[0];
        if (!sgx535_scene_use_link(&place, 0, true, &fs->event_pixelbe[n]))
            return false;
        poulsback_frame_put(&fs->bo[FS_USE_FRAGMENT], place.at, copy, sizeof(copy));
    }
    return true;
}
/* The first stream entry of a frame, from ENTRY of the scene's stream: IDXPRES3 set and the
 * WRAPCOUNT word after word 2 of its INDEXLIST (TA_WRAP). */
static void ta_header_build(uint32_t out[TA_HEADER / 4u], const uint32_t entry[TA_ENTRY / 4u])
{
    memcpy(out, entry, TA_WRAP_AT);
    out[ENTRY_LIST] |= INDEXLIST_PRES3;
    out[TA_WRAP_AT / 4u] = INDEXLIST_WRAPCOUNT;
    memcpy(out + TA_WRAP_AT / 4u + 1u, entry + TA_WRAP_AT / 4u, TA_ENTRY - TA_WRAP_AT);
}
/* FS's words, from G's shape as a frame of one draw: its buffers and stream headers. */
static int state_build(struct poulsback_frame_writer *w, struct state *fs, const struct group *g)
{
    struct sgx535_scene *scene = &fs->scene;
    struct sgx535_scene_place place[SCENE_SECTIONS];
    int ret = sgx535_scene_build(&g->shape, scene) ? 0 : POULSBACK_REFUSED(-EOPNOTSUPP);
    /* one page each */
    for (unsigned i = 0; !ret && i < FS_BOS; i++)
        ret = state_alloc(w, fs, fs_class[i], 4096, &fs->bo[i]);
    if (!ret) {
        scene->pbe[1] = TARGET_STAND_IN;
        state_places(fs, place);
        if (!sgx535_scene_link(scene, UINT32_MAX, place) || !state_srcsels(fs))
            ret = POULSBACK_REFUSED(-EINVAL);
    }
    if (ret) {
        for (unsigned i = 0; i < FS_BOS; i++)
            if (fs->bo[i].handle)
                state_bo_free(w, fs_class[i], &fs->bo[i]);
        memset(fs->bo, 0, sizeof(fs->bo));
        return ret;
    }
    for (unsigned i = 0; i < SCENE_SECTIONS; i++) {
        const struct sgx535_scene_layout l = sgx535_scene_layout(scene->colour, i);
        poulsback_frame_put(&fs->bo[l.buffer], l.offset, sgx535_scene_words(scene, i), l.bytes);
    }
    ta_header_build(fs->ta_mask, scene->stream);
    ta_header_build(fs->ta_clear, scene->stream + SCENE_STREAM_CLEAR);
    fs->depth_bytes = page_up(poulsback_frame_depth_bytes(fs->width, fs->height));
    fs->built = true;
    return 0;
}

static int arena_place(struct poulsback_frame_writer *w, struct state *fs, unsigned which,
                       uint32_t bytes, uint32_t alignment, const struct poulsback_frame_bo **bo,
                       uint32_t *offset)
{
    struct arena *a = &fs->arena[which];
    uint32_t at = align(a->used, alignment);
    if (bytes > arena_chunk[which])
        return POULSBACK_REFUSED(-E2BIG);
    if (!a->count || at + bytes > arena_bytes(which, a->current)) {
        uint32_t next = a->count ? a->current + 1u : 0;
        while (next < arena_chunks(which) && bytes > arena_bytes(which, next))
            next++;
        if (next == arena_chunks(which))
            return POULSBACK_PREPARE_NO_FIT;
        /* a chunk skipped as too small is made too */
        while (a->count <= next) {
            int ret = state_alloc(w, fs, arena_class[which], arena_bytes(which, a->count),
                                  &a->bo[a->count]);
            if (ret)
                return ret;
            a->count++;
        }
        a->current = next;
        at = 0;
    }
    *bo = &a->bo[a->current];
    *offset = at;
    a->used = at + bytes;
    return 0;
}
/* G's programs in FS's arenas, and what each of its draws copies: the vertex PDS program and the
 * stream entry. What they name besides is the frame state's. */
static int template_build(struct poulsback_frame_writer *w, struct state *fs, struct group *g)
{
    static const unsigned arena[FS_BOS] = {ARENA_PDS, ARENA_USE_VERTEX, ARENA_USE_FRAGMENT, ARENAS};
    struct template *t = &g->t;
    const struct poulsback_frame_bo *bo[SCENE_SECTIONS];
    struct sgx535_scene_place place[SCENE_SECTIONS];
    struct sgx535_scene scene;
    /* the solid SECONDARY program names an empty program in the event's code */
    uint32_t own = SCENE_DRAW_SECTIONS |
                   (g->inputs ? 0 : 1u << SCENE_EVENT_USE | 1u << SCENE_SECONDARY) |
                   (g->inputs != fs->scene.colour ? 1u << SCENE_VERTEX_USE : 0);
    if (!sgx535_scene_build(&g->shape, &scene))
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    state_places(fs, place);
    for (unsigned i = 0; i < SCENE_SECTIONS; i++) {
        const struct sgx535_scene_layout l = sgx535_scene_layout(scene.colour, i);
        uint32_t offset;
        if (!(own >> i & 1u))
            continue;
        int ret = arena_place(w, fs, arena[l.buffer], l.bytes, l.alignment, &bo[i], &offset);
        if (ret)
            return ret;
        place[i] = place_at(bo[i], offset, l.buffer);
    }
    if (!sgx535_scene_link(&scene, own | 1u << SCENE_VERTEX_PDS | 1u << SCENE_STREAM, place))
        return POULSBACK_REFUSED(-EINVAL);
    for (unsigned i = 0; i < SCENE_SECTIONS; i++)
        if (own >> i & 1u)
            poulsback_frame_put(bo[i], place[i].at, sgx535_scene_words(&scene, i),
                                sgx535_scene_layout(scene.colour, i).bytes);
    memcpy(t->vertex_pds, scene.vertex_pds, sizeof(t->vertex_pds));
    memcpy(t->entry, scene.stream + SCENE_STREAM_DRAW, sizeof(t->entry));
    /* The output vertex: 16 B (position) or 32 B (position and colour). */
    const uint32_t size = g->inputs ? 2u : 1u;
    const uint32_t partsize = CPU_PARTITION_DWORDS / (size * 4u) - 1u;
    const uint32_t advance = partsize < CPU_ADVANCE_MAX ? partsize : CPU_ADVANCE_MAX;
    t->entry[ENTRY_LIST] -= 3u; /* the triangle's index count; a draw adds its own */
    t->entry[ENTRY_LIST + 1u] = (uint32_t)w->indices.gpu_va;
    t->entry[ENTRY_LIST + 2u] |= CPU_INSTANCES << 28;
    t->entry[ENTRY_LIST + 3u] |= partsize << 28;
    t->entry[ENTRY_LIST + 4u] =
        (t->entry[ENTRY_LIST + 4u] & ~(0x7fu << 25)) | size << 25 | advance << 23;
    t->built = true;
    return 0;
}

/* A reservation changes caches only. Templates are recycled only in the frame's first one. */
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
    e = !fs->built ? state_build(w, fs, groups[0]) : 0;
    bool reset = false;
    for (uint32_t i = 0; !e && i < count; ++i) {
        if (!groups[i]->t.built) {
            /* A template may grow any of the arenas, even if a later build fails.
             * End before touching one if this operation borrows a place. A quick
             * reservation has no exact count until the plan runs here. */
            if (quick && !POULSBACK_SELFCHECK && !poulsback_frame_space_plan(w, s, &planned))
                return POULSBACK_PREPARE_NO_FIT;
            if (planned.total_extra > POULSBACK_FRAME_EXTRA_BOS)
                return POULSBACK_PREPARE_NO_FIT;
            e = template_build(w, fs, groups[i]);
        }
        if (e == POULSBACK_PREPARE_NO_FIT && first && !reset) {
            reset = true;
            e = state_reset_templates(w, fs);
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
            w->clear_argb = in[0].shape->scene.packed_background_argb;
            w->clear_captured = true;
        }
    }
    return e;
}

int poulsback_frame_writer_create(const struct poulsback_frame_bo_ops *ops,
                                  struct poulsback_frame_writer **out)
{
    struct poulsback_frame_writer *w = calloc(1, sizeof(*w));
    uint16_t *sequence = malloc(POULSBACK_FRAME_SEQUENCE * 2u);
    int ret = w && sequence ? 0 : -ENOMEM;
    /* glDrawArrays' indices */
    if (!ret) {
        w->ops = *ops;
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
/* The states go with the programs: their templates link the programs' addresses. */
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
    return &w->use;
}
static void frame_reset(struct poulsback_frame_writer *w)
{
    w->resolved_count = w->resolved_next = 0;
    w->load = w->prepared = false;
    w->load_code = w->load_object = NULL;
    w->fs = NULL;
    w->clear_captured = w->sampled = false;
    w->draw_count = w->vertex_bytes = w->gpu_pds_bytes = w->extra_count = w->window_bytes = 0;
    w->ta_samples = false;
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

static int draw_cpu(struct poulsback_frame_writer *w, const poulsback_frame_shape *s,
                    const struct poulsback_frame_vertices *in)
{
    const struct sgx535_window_mesh_request *m = &s->scene.foreground;
    struct group *g;
    struct draw x = {0};
    uint32_t bytes;
    int ret;
    if (!w->open || !in->count || in->count % 3u || !in->clip)
        return POULSBACK_REFUSED(-EINVAL);
    if (m->order != SGX535_WINDOW_MESH_DEINDEXED || m->version != SGX535_WINDOW_MESH_CLIP_VERSION ||
        m->interpolation != SGX535_WINDOW_MESH_NO_INPUT || !m->width || !m->height ||
        m->width > 2048 || m->height > 2048)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    if (w->window_bytes > TA_WINDOW - WINDOW_CPU_DRAW)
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
    w->window_bytes += VERTEX_PDS_DRAW + draw_ta_bytes(&x);
    w->vertex_bytes += bytes;
    use_draw(w, sgx535_isp_uses_zs(in->isp, in->isp_groups),
             sgx535_isp_writes_zs(in->isp, in->isp_groups), in->cover);
    return 0;
}
int poulsback_frame_draw(struct poulsback_frame_writer *w, const poulsback_frame_shape *s,
                         const struct poulsback_frame_vertices *in)
{
    const uint32_t stream = w->vertex_bytes, pds = w->gpu_pds_bytes;
    const int ret = draw_cpu(w, s, in);
    /* a refusal takes back the stream and PDS bytes its ISP record and state task used */
    if (ret)
        w->vertex_bytes = stream, w->gpu_pds_bytes = pds;
    return ret;
}

uint32_t poulsback_frame_job_zls_pitch(const struct poulsback_frame_job *job)
{
    uint32_t pitch = job->width;
    for (uint32_t i = 0; i < job->raster_count; i++) {
        const uint32_t zls = ((job->raster[i].value & SGX535_ZLS_EXTENT_MASK) >> 8) * 16u + 16u;
        if (job->raster[i].offset == ZLSCTL && zls > pitch)
            pitch = zls;
    }
    return pitch;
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

/* ENABLE, bit 31 of the stencil load base (0x48c) and store base (0x490): set on both when
 * stencil is loaded and stored apart from depth, as a chain's scratch holds it. */
#define STENCIL_BASE_ENABLE UINT32_C(0x80000000)

/* A chain job's ZLS base register: a plane the job loads from the scratch, or stores to it, takes
 * the scratch (SCRATCH_BO, its 1-based place in the BO list), the stencil plane at STENCIL_AT under
 * STENCIL_BASE_ENABLE. The rest stay on the attachment at offset 0, the stencil bases too when the
 * scratch has no stencil plane. 0xcb0, the bases' top address bits, stays the attachment's, and
 * SUBMIT refuses a scratch outside its 256 MiB window. */
static void chain_base(struct poulsback_submit_reg *r, const struct poulsback_frame_depth_chain *c,
                       uint32_t scratch_bo, uint32_t stencil_at)
{
    const bool stencil = r->offset == 0x48c || r->offset == 0x490;
    const bool load = r->offset == 0x484 || r->offset == 0x48c;
    if (r->offset == 0xcb0 || (stencil && !c->stencil) ||
        !(load ? c->load_scratch : c->store_scratch))
        return;
    r->bo = scratch_bo;
    r->bo_offset = stencil ? stencil_at : 0;
    if (stencil)
        r->value = STENCIL_BASE_ENABLE;
}

/* The scratch is listed after the depth and the target and before the continuation's BOs, written
 * only when the job stores it. */
static void chain_job(struct poulsback_frame_job *job, const struct poulsback_frame_buffer *depth)
{
    const struct poulsback_frame_depth_chain *c = chain_of(depth);
    if (!c)
        return;
    job->bos[job->bo_count++] = (struct poulsback_submit_bo){
        c->scratch_handle, c->store_scratch ? POULSBACK_SUBMIT_BO_WRITE : 0};
    for (uint32_t i = 0; i < job->raster_count; i++)
        if (SCENE_RASTER_DEPTH >> i & 1u)
            chain_base(&job->raster[i], c, job->bo_count, (uint32_t)chain_bytes(c, false));
}

static struct sgx535_background_binding background_binding(const struct poulsback_frame_writer *w,
                                                           const struct poulsback_frame_bo *code,
                                                           const struct poulsback_frame_bo *object)
{
    return (struct sgx535_background_binding){
        .epoch = 1,
        .parameter_storage_id = KERNEL_STORAGE,
        .fragment_bank_index = code_bank(code->gpu_va, 1),
        .pds_exec_base = PDS_EXEC_BASE,
        .bif_3d_req_base = PARAMETER_VA,
        .parameter_va = PARAMETER_VA,
        .parameter_bytes = PARAMETER_BYTES,
        .resources = {{code->handle, code->gpu_va, code->size, SGX535_BACKGROUND_USE,
                       SGX535_TASK_ACCESS_READ},
                      {w->pds.handle, w->pds.gpu_va, w->pds.size, SGX535_BACKGROUND_PDS,
                       SGX535_TASK_ACCESS_READ},
                      {object->handle, object->gpu_va, object->size, SGX535_BACKGROUND_RASTGEOM,
                       SGX535_TASK_ACCESS_READ}}};
}

/* The clear program holds its colour, so each colour has a place of its own in the slot's code BO,
 * by a hash into the 64 places after the other backgrounds' program. Colours that take turns then
 * change no code. */
static uint32_t constant_code_at(uint32_t argb)
{
    return SGX535_BACKGROUND_NORMALIZED_USE_OFFSET + 32u * (argb * UINT32_C(0x9e3779b1) >> 26);
}
static int constant_background(struct poulsback_frame_writer *w, struct poulsback_frame_job *job,
                               uint32_t object_bo)
{
    const struct poulsback_frame_bo *code = &w->background_code, *object = &w->background_object;
    const struct sgx535_background_request request = {.version =
                                                          SGX535_BACKGROUND_WINDOW_MESH_VERSION,
                                                      .core_id = SGX535_ENGINE121_CORE_ID,
                                                      .revision = SGX535_ENGINE121_REVISION,
                                                      .width = job->width,
                                                      .height = job->height,
                                                      .packed_argb = w->clear_argb};
    const struct sgx535_background_placement placement = {
        constant_code_at(w->clear_argb), POULSBACK_FRAME_GPU_PDS + align(w->gpu_pds_bytes, 32), 0};
    const struct sgx535_background_binding binding = background_binding(w, code, object);
    struct sgx535_background_bound bg;
    if (!w->clear_captured || sgx535_background_window_mesh_bind_placed(
                                  &request, &placement, &binding, &bg) != SGX535_TASK_OK)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    struct poulsback_submit_reg *tag = NULL;
    for (uint32_t i = 0; i < job->raster_count; ++i)
        if (job->raster[i].offset == 0x4c4)
            tag = &job->raster[i];
    /* The frame's own draw-mask and depth controls stay; the leaf's default ones are not
     * installed. */
    if (!tag)
        return POULSBACK_REFUSED(-EPROTO);
    int e = background_copy(&bg.image, code, &w->pds, object);
    if (!e)
        *tag = (struct poulsback_submit_reg){0x4c4, bg.bgobjtag_word & 0x3f000000u, object_bo, 0};
    return e;
}

/* The sampled object's request for the render's target, its PDS leaf LEAF bytes after the first one
 * at the dynamic PDS tail. TEXTURE_WIDTH is the unregioned frame's logical width: a region samples
 * its left job->width texels (docs/internals/mesa/frames.md#region-frame-state). A mixed frame's
 * continuation over colour rows wider than the frame's pitch names the rows' width (the target's
 * stride / 4). */
static struct sgx535_background_stride_load_request
stride_load(const struct poulsback_frame_writer *w, const struct poulsback_frame_buffer *target,
            const struct poulsback_frame_job *job, uint32_t leaf, uint32_t texture_width)
{
    return (struct sgx535_background_stride_load_request){
        .target = {target->handle,
                   target->gpu_va,
                   target->size,
                   SGX535_BACKGROUND_TARGET,
                   SGX535_TASK_ACCESS_READ | SGX535_TASK_ACCESS_WRITE,
                   {0, 0}},
        .width = job->width,
        .height = job->height,
        .pitch_bytes = target->stride,
        .pds_offset = POULSBACK_FRAME_GPU_PDS + align(w->gpu_pds_bytes, 32) + leaf,
        .texture_width = texture_width,
    };
}

/* Binds the sampled object to the render's target and idle slot. The frame's BGOBJ mask, depth and
 * ZLS controls still govern the render. */
static int sampled_background(struct poulsback_frame_writer *w,
                              const struct poulsback_frame_buffer *target,
                              struct poulsback_frame_job *job, uint32_t object_bo,
                              uint32_t texture_width)
{
    const struct poulsback_frame_bo *code = w->load_code, *object = w->load_object;
    const struct sgx535_background_stride_load_request request =
        stride_load(w, target, job, 0, texture_width);
    const struct sgx535_background_binding binding = background_binding(w, code, object);
    struct sgx535_background_bound bg, scratch;
    struct poulsback_submit_reg *tag = NULL;
    bool control = false, depth = false;
    int ret;

    if (target->twiddled || target->format != POULSBACK_FRAME_TARGET_B8G8R8A8 ||
        sgx535_background_stride_load_bind(&request, &binding, &bg, &scratch) != SGX535_TASK_OK)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    for (uint32_t i = 0; i < job->raster_count; i++) {
        struct poulsback_submit_reg *r = &job->raster[i];
        if (r->offset == 0x4c4)
            tag = r;
        else if (r->offset == 0x4bc)
            control = r->value == bg.bgobj_word;
        else if (r->offset == 0x4b8)
            depth = r->value == bg.bgdepth_word;
    }
    if (!tag || !control || !depth)
        return POULSBACK_REFUSED(-EPROTO);
    ret = background_copy(&bg.image, code, &w->pds, object);
    if (!ret) {
        *tag = (struct poulsback_submit_reg){0x4c4, bg.bgobjtag_word & 0x3f000000u, object_bo, 0};
        POULSBACK_TRACE("frame: sampled background BO %u, target BO %u, %u draws\n", object->handle,
                        target->handle, w->draw_count);
    }
    return ret;
}
/* A raster-only job of the frame's one sampled draw
 * (docs/internals/mesa/frames.md#raster-only-utility-frames): the sampled object replaces the
 * constant background, IPFMISC PROCESSEMPTY shades every (empty) tile with it, and ZLSCTL 0 loads
 * and stores no depth. The draw's TA stream is written but never read. */
static int raster_only(struct poulsback_frame_writer *w, struct poulsback_frame_job *job,
                       uint32_t object_bo)
{
    struct poulsback_submit_reg *tag = NULL, *ipfmisc = NULL, *zls = NULL, *control = NULL,
                                *depth = NULL;
    for (uint32_t i = 0; i < job->raster_count; i++)
        switch (job->raster[i].offset) {
        case 0x4c4:
            tag = &job->raster[i];
            break;
        case 0x4bc:
            control = &job->raster[i];
            break;
        case 0x4b8:
            depth = &job->raster[i];
            break;
        case IPFMISC:
            ipfmisc = &job->raster[i];
            break;
        case ZLSCTL:
            zls = &job->raster[i];
            break;
        }
    /* the launch prefix writes IPFMISC (UPASSSTART) */
    if (!tag || !ipfmisc || !control || !depth)
        return POULSBACK_REFUSED(-EPROTO);
    const struct poulsback_frame_bo *code = &w->background_code, *object = &w->background_object;
    const struct sgx535_background_sample_request request = {
        .width = job->width,
        .height = job->height,
        .words = {w->sample.words[0], w->sample.words[1], w->sample.words[2]},
        .uv = {w->sample.uv[0], w->sample.uv[1], w->sample.uv[2], w->sample.uv[3]},
        .pds_offset = POULSBACK_FRAME_GPU_PDS + align(w->gpu_pds_bytes, 32),
    };
    const struct sgx535_background_binding binding = background_binding(w, code, object);
    struct sgx535_background_bound bg, scratch;
    if (sgx535_background_sample_bind(&request, &binding, &bg, &scratch) != SGX535_TASK_OK)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    /* the frame's BGOBJ and BGOBJDEPTH words are the sampled object's too */
    if (control->value != bg.bgobj_word || depth->value != bg.bgdepth_word)
        return POULSBACK_REFUSED(-EPROTO);
    int ret = background_copy(&bg.image, code, &w->pds, object);
    if (ret)
        return ret;
    if (zls)
        zls->value = 0;
    ipfmisc->value |= IPFMISC_PROCESSEMPTY;
    *tag = (struct poulsback_submit_reg){0x4c4, bg.bgobjtag_word & 0x3f000000u, object_bo, 0};
    job->ta_count = 0;
    job->continuation = 0;
    job->raster_only = true;
    POULSBACK_TRACE("frame: raster-only %ux%u, texture %08x\n", job->width, job->height,
                    w->sample.words[2]);
    return 0;
}
/* The sampled object's request for a target the stride load does not take (twiddled, or a form
 * other than B8G8R8A8): one level of the target's stored form, nearest and clamped, so the tile's
 * pixel comes back as the target holds it (docs/internals/mesa/frames.md#what-the-writer-builds):
 * 16-bit forms as U8X4, A8 and R8 as replicated U8, R8G8 as U88. A twiddled square level is sampled
 * at its size; stride rows as the frame's width, or the rows' own width when the frame is narrower,
 * their pitch the texture unit's (rows of 32 texels). Nonzero: no such texture. */
static int target_sample(const struct poulsback_frame_buffer *target,
                         const struct poulsback_frame_job *job, uint32_t pds_offset,
                         struct sgx535_background_sample_request *out)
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
    const uint32_t b = bytes[target->format];
    uint32_t width = target->twiddled && target->level_width ? target->level_width : job->width;
    uint32_t height = target->twiddled && target->level_height ? target->level_height : job->height;
    if (!target->twiddled && ((width + 31u) & ~31u) * b != target->stride) {
        width = target->stride / b;
        if (target->stride % b || width % 32u)
            return -1;
    }
    struct sgx535_texture_layout layout;
    if ((target->twiddled && width != height) ||
        sgx535_texture_layout_init(&layout, SGX535_TEXTURE_2D, texel[target->format], width, height,
                                   1, 0, !target->twiddled) != SGX535_TEXTURE_OK ||
        layout.level_pitch[0] != (target->twiddled ? 0u : target->stride) ||
        sgx535_texture_words(&layout, &nearest, &(struct sgx535_texture_view){0},
                             (uint32_t)target->gpu_va, out->words) != SGX535_TEXTURE_OK)
        return -1;
    out->width = job->width;
    out->height = job->height;
    out->uv[0] = out->uv[2] = 0.0f;
    out->uv[1] = (float)job->width / (float)width;
    out->uv[3] = (float)job->height / (float)height;
    out->use_offset = out->object_offset = 0;
    out->pds_offset = pds_offset;
    return 0;
}

/* SUBMIT's continuation (docs/internals/mesa/frames.md#what-the-writer-builds): a loading frame's
 * own background, else the sampled object bound to the target in the continuation buffers. A target
 * neither samples leaves none, and the kernel then cannot split the scene. */
static int continuation(struct poulsback_frame_job *job, struct poulsback_frame_writer *w,
                        const struct poulsback_frame_buffer *target, uint32_t object_bo,
                        uint32_t texture_width)
{
    struct sgx535_background_bound bg, scratch;
    job->continuation = 0;
    if (w->load_object) {
        for (uint32_t i = 0; i < job->raster_count; i++)
            if (job->raster[i].offset == 0x4c4)
                job->continuation = object_bo | (job->raster[i].value & 0x3f000000u);
        return 0;
    }
    if (!w->cont_object)
        return 0;
    const uint32_t leaf = align(SGX535_BACKGROUND_BYTES, 32);
    const struct sgx535_background_binding binding =
        background_binding(w, w->cont_code, w->cont_object);
    if (target->twiddled || target->format != POULSBACK_FRAME_TARGET_B8G8R8A8) {
        struct sgx535_background_sample_request sample;
        if (target_sample(target, job, POULSBACK_FRAME_GPU_PDS + align(w->gpu_pds_bytes, 32) + leaf,
                          &sample) ||
            sgx535_background_sample_bind(&sample, &binding, &bg, &scratch) != SGX535_TASK_OK)
            return 0;
    } else {
        const struct sgx535_background_stride_load_request request =
            stride_load(w, target, job, leaf, texture_width);
        if (sgx535_background_stride_load_bind(&request, &binding, &bg, &scratch) != SGX535_TASK_OK)
            return 0;
    }
    int ret = background_copy(&bg.image, w->cont_code, &w->pds, w->cont_object);
    if (ret)
        return ret;
    job->bos[job->bo_count++] = (struct poulsback_submit_bo){w->cont_code->handle, 0};
    job->bos[job->bo_count++] = (struct poulsback_submit_bo){w->cont_object->handle, 0};
    job->continuation = job->bo_count | (bg.bgobjtag_word & 0x3f000000u);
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

/* The PBE words of a frame of FS into TARGET, whose pixel has BYTES and PACKMODE: the second emit's
 * source 0 (PACKMODE 31:28, MEMLAYOUT 27:26, LINESTRIDE 25:16 in pairs of pixels less one, COUNT
 * 15:8), the address, the first emit's source 0 (XSIZE 31:28, YSIZE 27:24) and the clip's last row
 * and column, the frame's. A twiddled target's sizes and stride are its level's (EMGD's transfer
 * queue writes sub-rectangles of twiddled surfaces so); a sub-tile level (TAIL) has no size and
 * uses one tile. */
static void pbe_words(const struct state *fs, const struct poulsback_frame_buffer *target,
                      uint32_t bytes, uint32_t packmode, bool tail, uint32_t words[4])
{
    const uint32_t width = level_width(fs, target), height = level_height(fs, target);
    const uint32_t pitch = target->twiddled ? width : target->stride / bytes;
    words[0] =
        packmode << 28 | (target->twiddled ? 2u << 26 : 0u) | (pitch - 1u) / 2u << 16 | 0x8000u;
    words[1] = (uint32_t)target->gpu_va;
    words[2] = target->twiddled && !tail ? (uint32_t)(__builtin_ctz(width) - 4) << 28 |
                                               (uint32_t)(__builtin_ctz(height) - 4) << 24
                                         : 0u;
    words[3] = (fs->height - 1u) << 12 | (fs->width - 1u);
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
    /* A depthless region needs only the colour's pitch, the PBE's LINESTRIDE. A depth attachment
     * keeps its own at the ZLS, under any colour form. */
    *mixed_pitch =
        fs->no_depth && !depth->stride
            ? linear && linear_pitch && target->region_width && target->stride != fs->stride
            : depth->stride && depth->stride >= fs->width * 4u && !(depth->stride & 127u) &&
                  depth->stride <= 8192u &&
                  (uint64_t)depth->stride * ((fs->height + 31u) & ~31u) <= depth->size &&
                  (!linear || linear_pitch);
    *mip_tail = target->twiddled && target->format < POULSBACK_FRAME_TARGET_A8 && width &&
                width <= 8 && height == width;
    /* The MONO forms are stride rows only; LINESTRIDE (10 bits of pixel pairs less one) reaches
     * 2048 pixels at most. */
    return target->format <= POULSBACK_FRAME_TARGET_LAST &&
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
           depth->size >= fs->depth_bytes && (!depth->stride || *mixed_pitch);
}

/* S's shape for a frame of WIDTH x HEIGHT at the same origin. */
static void region_shape(const poulsback_frame_shape *s, uint32_t width, uint32_t height,
                         poulsback_frame_shape *out)
{
    *out = *s;
    out->scene.foreground.width = width;
    out->scene.foreground.height = height;
}
/* Frees FS, a region frame state whose groups or arenas are full: the next build starts from a
 * fresh one, without the wait state_reset_templates needs (state_evict's rule). */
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
    poulsback_frame_shape shape;
    struct state *fs = NULL;
    int ret = 0;
    for (unsigned attempt = 0; attempt < 2; attempt++) {
        if (fs)
            region_state_drop(w, fs);
        region_shape(&w->draws[0].g->shape, width, height, &shape);
        ret = poulsback_frame_state_get(w, &shape, &fs);
        if (ret)
            return ret;
        for (uint32_t i = 0; !ret && i < w->draw_count; i++) {
            const struct group *g = w->draws[i].g;
            if (i && g == w->draws[i - 1u].g) {
                w->region[i] = w->region[i - 1u];
                continue;
            }
            region_shape(&g->shape, width, height, &shape);
            ret = poulsback_frame_group_get(fs, &shape, &w->region[i]);
        }
        if (!ret && !fs->built)
            ret = state_build(w, fs, w->region[0]);
        for (uint32_t i = 0; !ret && i < w->draw_count; i++)
            if (!w->region[i]->t.built)
                ret = template_build(w, fs, w->region[i]);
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
/* The first tile (column 31:24, row 15:8 of the terminate record's box) of a depthless region frame
 * of WIDTH x HEIGHT whose region starts at pixel (X0, Y0), a whole tile. The raster's DPM
 * deallocation frees a macrotile's parameter pages as the ISP renders it, and on the GMA 500 a
 * box that missed a macrotile left its pages allocated. So the box starts no later than the last
 * tile before the macrotile split on each axis (sgx535_engine121_macrotile_tiles) and reaches every
 * macrotile; the last holds its far corner. 0: the frame starts at the origin. */
static uint32_t region_first_tile(uint32_t width, uint32_t height, uint32_t x0, uint32_t y0)
{
    const uint32_t mx = sgx535_engine121_macrotile_tiles((width + 15u) / 16u);
    const uint32_t my = sgx535_engine121_macrotile_tiles((height + 15u) / 16u);
    const uint32_t left = x0 / 16u < mx ? x0 / 16u : mx - 1u;
    const uint32_t top = y0 / 16u < my ? y0 / 16u : my - 1u;
    return left << 24 | top << 8;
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
     * window's logical width (sgx535_background_stride_load_pitch): a region it would not sample at
     * the target's pitch ends whole, before anything changes. */
    if ((w->load_object || w->cont_object) &&
        sgx535_background_stride_load_pitch(window->width, height) != target->stride)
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

int poulsback_frame_end(struct poulsback_frame_writer *w,
                        const struct poulsback_frame_buffer *target,
                        const struct poulsback_frame_buffer *depth, struct poulsback_frame_job *job)
{
    struct poulsback_frame_buffer region_depth, region_target;
    uint8_t *ta;
    uint32_t vertex_pds[VERTEX_PDS_DRAW / 4u], cpu_entry[TA_ENTRY / 4u];
    uint32_t event[sizeof(((struct sgx535_scene *)0)->event_pds) / 4u];
    uint32_t pbe[PBE_BYTES / 4u];
    uint32_t event_at, pbe_at, ta_at, ta_bytes, n = 0, object_bo = 0, objects = 0;
    /* a target's pixel, PACKMODE (HW-TEX-004; MONO16 7, MONO8 8) and final-emit SRCSEL */
    static const uint8_t pixel[] = {4, 2, 2, 2, 1, 1, 2}, packmode[] = {0, 3, 4, 5, 8, 8, 7},
                         srcsel[] = {0, 0, 0, 0, 0, 1, 1};
    const uint32_t bytes =
        target && target->format <= POULSBACK_FRAME_TARGET_LAST ? pixel[target->format] : 4u;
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
    const uint32_t texture_width = w->fs->width;
    /* a region is asked only for a stride BGRA8 target, outside a depth chain */
    if (POULSBACK_SELFCHECK && target->region_width &&
        ((depth && chain_of(depth)) || target->twiddled ||
         target->format != POULSBACK_FRAME_TARGET_B8G8R8A8))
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
    uint32_t term_start = 0, region_x = 0, region_y = 0;
    if (target->region_width &&
        !region_frame(w, target, depth, bytes, &region_depth, &region_target)) {
        region_x = target->region_x, region_y = target->region_y;
        depth = &region_depth, target = &region_target;
    }
    struct state *fs = w->fs;
    if (fs->no_depth && (region_x || region_y))
        term_start = region_first_tile(fs->width, fs->height, region_x, region_y);
    if (!chain_valid(w, target, depth) ||
        !end_fits(fs, target, depth, bytes, &mixed_pitch, &mip_tail))
        return POULSBACK_REFUSED(-EINVAL);
    for (uint32_t i = 0; i < w->draw_count; i++)
        objects += !w->draws[i].gpu;
    event_at = objects * VERTEX_PDS_DRAW;
    pbe_at = align(event_at + sizeof(event), 16);
    ta_at = align(pbe_at + PBE_BYTES, 16);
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
    ta_bytes = TA_HEADER + TA_TRAILER;
    for (uint32_t i = 0; i < w->draw_count; i++)
        ta_bytes += draw_ta_bytes(&w->draws[i]);
    if (ta_at + ta_bytes > POULSBACK_FRAME_GPU_PDS || POULSBACK_FRAME_GPU_PDS > w->pds.size)
        return POULSBACK_REFUSED(-E2BIG);
    /* The terminate copy goes after the stream when the TA window left it room; else the frame
     * renders every tile from the origin. */
    const uint32_t term_at = align(ta_at + ta_bytes, 32);
    if (term_start &&
        term_at + TASK_PDS_BYTES + sizeof(fs->scene.terminate) > POULSBACK_FRAME_GPU_PDS) {
        POULSBACK_TRACE("frame: region renders from the origin, no room for its terminate\n");
        term_start = 0;
    }
    /* in order: the slot is write-combined */
    ta = w->pds.map + ta_at;
    memcpy(ta, depth_clear ? fs->ta_clear : fs->ta_mask, TA_HEADER);
    ta_bytes = TA_HEADER;
    objects = 0;
    for (uint32_t i = 0; i < w->draw_count; i++) {
        const struct draw *d = &w->draws[i];
        const struct template *t = &d->g->t;
        uint8_t *entry = ta + ta_bytes;
        if (d->gpu) {
            /* the group's STATE, a backend program's own after it, the tail */
            memcpy(entry, t->entry, TA_STATE);
            memcpy(entry + TA_STATE, d->state.word, own_state_bytes(d));
            entry += own_state_bytes(d);
            ta_bytes += own_state_bytes(d);
            memcpy(entry + TA_STATE, d->tail, sizeof(d->tail));
            ta_bytes += TA_GPU_ENTRY;
            continue;
        }
        const uint32_t pds_at = VERTEX_PDS_DRAW * objects++;
        const uint64_t pds_va = w->pds.gpu_va + pds_at;
        ta_bytes += TA_ENTRY;
        memcpy(vertex_pds, t->vertex_pds, VERTEX_PDS_DRAW);
        vertex_pds[0] = (uint32_t)w->vertices.gpu_va + d->offset;
        memcpy(w->pds.map + pds_at, vertex_pds, VERTEX_PDS_DRAW);
        memcpy(cpu_entry, t->entry, TA_ENTRY);
        cpu_entry[ENTRY_LIST] += d->count;
        cpu_entry[ENTRY_LIST + 3u] =
            sgx535_scene_pds_address(cpu_entry[ENTRY_LIST + 3u], SCENE_STREAM_PDS, pds_va);
        memcpy(entry, cpu_entry, TA_STATE);
        if (d->pixel) {
            memcpy(entry + TA_STATE, d->state.word, TA_STATE);
            entry += TA_STATE;
            ta_bytes += TA_STATE;
        }
        memcpy(entry + TA_STATE, cpu_entry + ENTRY_LIST, TA_ENTRY - TA_STATE);
    }
    {
        uint32_t trailer[TA_TRAILER / 4u];
        memcpy(trailer, fs->scene.stream + SCENE_STREAM_END, sizeof(trailer));
        if (term_start) {
            /* the terminate's own copy: its PDS program, then the record it reads */
            const uint64_t va = w->pds.gpu_va + term_at;
            uint32_t task[sizeof(fs->scene.terminate_pds) / 4u];
            const uint32_t record[2] = {fs->scene.terminate[0],
                                        fs->scene.terminate[1] | term_start};
            memcpy(task, fs->scene.terminate_pds, sizeof(task));
            task[0] = (uint32_t)va + TASK_PDS_BYTES;
            memcpy(w->pds.map + term_at, task, sizeof(task));
            memcpy(w->pds.map + term_at + TASK_PDS_BYTES, record, sizeof(record));
            trailer[0] = sgx535_scene_pds_address(trailer[0], SCENE_STREAM_PDS, va);
        }
        memcpy(ta + ta_bytes, trailer, TA_TRAILER);
    }
    memcpy(event, fs->scene.event_pds, sizeof(event));
    event[SCENE_EVENT_PBE] = (uint32_t)w->pds.gpu_va + pbe_at;
    /* A target whose final emit selects another part of the tile links its SRCSEL copy. */
    event[SCENE_EVENT_PIXELBE] = fs->event_pixelbe[srcsel[target->format]];
    /* The clipped write extent, never the final row's padding. */
    const uint64_t extent =
        target->twiddled
            ? (uint64_t)level_width(fs, target) * level_height(fs, target) * bytes
            : (uint64_t)(fs->height - 1u) * target->stride + (uint64_t)fs->width * bytes;
    if ((target->gpu_va & 3u) || target->gpu_va > UINT32_MAX || extent > target->size)
        return POULSBACK_REFUSED(-EINVAL);
    pbe_words(fs, target, bytes, packmode[target->format], mip_tail, pbe);
    if (mip_tail && w->load)
        POULSBACK_TRACE("frame: loaded sub-tile %ux%u PBE %08x %08x %08x %08x target BO %u\n",
                        fs->width, fs->height, pbe[0], pbe[1], pbe[2], pbe[3], target->handle);
    memcpy(w->pds.map + event_at, event, sizeof(event));
    memcpy(w->pds.map + pbe_at, pbe, PBE_BYTES);
    job->stream_bytes = w->vertex_bytes;
    job->width = fs->width;
    job->height = fs->height;
    job->bos[n++] = (struct poulsback_submit_bo){w->pds.handle, 0};
    job->bos[n++] = (struct poulsback_submit_bo){w->vertices.handle, 0};
    for (unsigned i = 0; i < FS_BOS; i++)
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
    job->bos[n++] = (struct poulsback_submit_bo){target->handle, POULSBACK_SUBMIT_BO_WRITE};
    job->bo_count = n;
    job->ta_count = SCENE_TA_REGISTERS;
    job->raster_count = SCENE_RASTER_REGISTERS;
    for (uint32_t i = 0; i < SCENE_TA_REGISTERS; i++)
        job->ta[i] = (struct poulsback_submit_reg){sgx535_scene_ta[i].offset,
                                                   sgx535_scene_ta[i].value, 0, 0};
    for (uint32_t i = 0; i < SCENE_RASTER_REGISTERS; i++)
        job->raster[i] = (struct poulsback_submit_reg){
            sgx535_scene_raster[i].offset, sgx535_scene_raster[i].value,
            SCENE_RASTER_DEPTH >> i & 1u ? n - 1u : 0u, 0}; /* depth: the second to last BO */
    job->ta[SCENE_TA_STREAM].bo = 1u + JOB_SLOT_PDS;
    job->ta[SCENE_TA_STREAM].bo_offset = ta_at;
    job->raster[SCENE_RASTER_EVENT].bo = 1u + JOB_SLOT_PDS;
    job->raster[SCENE_RASTER_EVENT].bo_offset = event_at;
    /* A frame without depth loads its colour only (ZLS load bits only with a depth/stencil buffer,
     * as EMGD's GL does). A job stores nothing when its planes are discarded, absent, or loaded
     * from the buffer it stores them to and unwritten
     * (docs/internals/mesa/frames.md#unchanged-depth), and only with NOSTORE_SPLIT: a kernel
     * without it would HOLD such a job's second out of memory. */
    const bool zs_unchanged = load_depth && !chain && !w->use.zs_written;
    const bool zs_skip =
        depth->nostore_split && (depth->no_depth_store || zs_unchanged || fs->no_depth);
    const uint32_t zls_pitch = mixed_pitch && depth->stride / 4u ? depth->stride / 4u : fs->width;
    if (zls_pitch > 4096u)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    /* No forced load meets an empty tile with PROCESSEMPTY clear: a loading job keeps its mask
     * entry. */
    job->raster[SCENE_RASTER_ZLSCTL].value = sgx535_scene_zlsctl(
        &(struct sgx535_scene_zls){.pitch = zls_pitch,
                                   .load = load_depth,
                                   .store = !zs_skip,
                                   .tiled = depth->tiled,
                                   .force_store = !term_start,
                                   .load_scratch = chain && chain->load_scratch,
                                   .store_scratch = chain && chain->store_scratch,
                                   .scratch_stencil = chain && chain->stencil});
    chain_job(job, depth);
    job->raster_only = false;
    if (sampled)
        ret = raster_only(w, job, object_bo);
    else
        ret = w->load_object ? sampled_background(w, target, job, object_bo, texture_width)
                             : constant_background(w, job, object_bo);
    job->ta_samples = w->ta_samples && !job->raster_only;
    /* a mixed frame's colour, wider than its own pitch, is sampled as a texture of its rows' width,
     * of which the continuation reads the left job->width texels */
    if (!ret && !sampled)
        ret = continuation(job, w, target, object_bo,
                           depth->stride && target != &region_target && target->stride != fs->stride
                               ? target->stride / 4u
                               : texture_width);
    if (ret)
        return ret;
    fs->last_use = ++w->frames;
    return 0;
}

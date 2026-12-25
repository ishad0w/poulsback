// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "poulsback_frame.h"
#include "poulsback_bo_uapi.h"
#include "poulsback_refuse.h"
#include "sgx535_depth_state.h"
#include "sgx535_engine121.h"
#include "sgx535_isp_words.h"
#include "sgx535_mesh.h"
#include "sgx535_mte_state.h"
#include "sgx535_texture_words.h"
#include "sgx535_reloc_value.h"
#include "sgx535_pixel_pds.h"
#include "sgx535_use_code_bank.h"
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

/* VALUE for relocation R to VA in OWNER. */
static bool reloc_value(const struct sgx535_task_packet_reloc *r, uint64_t va,
                        const struct poulsback_frame_bo *owner, uint32_t *value)
{
    const uint32_t bank[2] = {code_bank(owner->gpu_va, 0), code_bank(owner->gpu_va, 1)};
    return va <= UINT32_MAX && !(va & (r->alignment - 1u)) && va >= owner->gpu_va &&
           va - owner->gpu_va + r->span_bytes <= owner->size &&
           sgx535_reloc_value(r, owner->gpu_va, owner->size, va, bank, value);
}
static bool relocate(uint8_t *bytes, uint32_t at, const struct sgx535_task_packet_reloc *r,
                     uint64_t va, const struct poulsback_frame_bo *owner)
{
    uint32_t value;
    if (!reloc_value(r, va, owner, &value))
        return false;
    st32(bytes + at, (ld32(bytes + at) & ~r->mask) | (value & r->mask));
    return true;
}

/* Every scalar of a shape: its identity apart from the uniform words. */
static uint32_t shape_key(const poulsback_frame_shape *s, bool gpu_flat, uint32_t key[64])
{
    const struct sgx535_window_mesh_request *m = &s->mesh.scene.foreground;
    uint32_t n = 0;
#define K(x) key[n++] = (x)
    K(gpu_flat);
    K(s->mesh.version), K(s->mesh.format), K(s->mesh.no_depth), K(s->mesh.reserved);
    K(s->mesh.scene.version);
    K(s->mesh.scene.reserved[0]), K(s->mesh.scene.reserved[1]);
    K(m->version), K(m->profile), K(m->core_id), K(m->revision), K(m->width), K(m->height);
    K(m->order), K(m->interpolation), K(m->uniform_word_count);
    K(m->reserved[0]), K(m->reserved[1]), K(m->reserved[2]), K(m->cull);
    memcpy(key + n, &m->window, sizeof(m->window));
    n += sizeof(m->window) / 4u;
    memcpy(key + n, &s->samples, sizeof(s->samples));
    n += sizeof(s->samples) / 4u;
#undef K
    return n;
}
_Static_assert(21u + sizeof(struct sgx535_window_mesh_window) / 4u +
                       sizeof(struct sgx535_single_sample_source) / 4u <=
                   64u,
               "shape key");
static bool group_is(const struct group *g, const poulsback_frame_shape *s, const uint32_t *key,
                     uint32_t words)
{
    const struct sgx535_window_mesh_request *m = &s->mesh.scene.foreground;
    return g->key_words == words && !memcmp(g->key, key, words * 4u) &&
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
    sgx535_depth_window_mesh_ordered_destroy(fs->source);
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
/* Drops every template of FS and refills its arenas from their first chunk. */
static int state_reset_templates(struct poulsback_frame_writer *w, struct state *fs)
{
    int ret = w->ops.idle(w->ops.data);
    if (ret)
        return ret;
    for (uint32_t i = 0; i < fs->group_count; i++)
        fs->groups[i]->t[0].built = fs->groups[i]->t[1].built = false;
    for (unsigned i = 0; i < ARENAS; i++)
        fs->arena[i].current = fs->arena[i].used = 0;
    return 0;
}

static bool state_is(const struct state *fs, const poulsback_frame_shape *s)
{
    const struct sgx535_window_mesh_request *m = &s->mesh.scene.foreground;
    return fs->version == m->version && fs->width == m->width && fs->height == m->height &&
           fs->no_depth == s->mesh.no_depth;
}

/* 0, or a negative errno (an idle failure keeps its own). */
static int poulsback_frame_state_get(struct poulsback_frame_writer *w,
                                     const poulsback_frame_shape *s, struct state **out)
{
    const struct sgx535_window_mesh_request *m = &s->mesh.scene.foreground;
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
    fs->version = m->version;
    fs->width = m->width;
    fs->height = m->height;
    fs->no_depth = s->mesh.no_depth;
    fs->stride = (m->width * 4u + 127u) & ~127u;
    *slot = fs;
    *out = fs;
    return 0;
}

/* The group of frame state FS for SHAPE (GPU_FLAT: a GPU draw's flat colour), in *OUT. 0, a
 * negative errno, or POULSBACK_PREPARE_NO_FIT: the groups are full and a draw is open or RESET is
 * false (a prepare past its first item holds the groups it resolved). */
static int poulsback_frame_group_get(struct poulsback_frame_writer *w, struct state *fs,
                                     const poulsback_frame_shape *s, bool gpu_flat, bool reset,
                                     struct group **out)
{
    const struct sgx535_window_mesh_request *m = &s->mesh.scene.foreground;
    uint32_t key[64], words = shape_key(s, gpu_flat, key);
    struct group *g;
    if (fs->last_group && group_is(fs->last_group, s, key, words)) {
        *out = fs->last_group;
        return 0;
    }
    for (uint32_t i = 0; i < fs->group_count; i++)
        if (group_is(fs->groups[i], s, key, words)) {
            *out = fs->last_group = fs->groups[i];
            return 0;
        }
    if (m->uniform_word_count > SGX535_FRAGMENT_UNIFORM_WORDS ||
        (m->uniform_word_count && !m->uniforms))
        return -EINVAL;
    if (fs->group_count == GROUPS) {
        /* Only at a frame's first draw: no open draw names a group. */
        if (!reset || w->draw_count || w->prepared)
            return POULSBACK_PREPARE_NO_FIT;
        int e = state_reset_templates(w, fs);
        if (e)
            return e;
        for (uint32_t i = 0; i < fs->group_count; i++)
            free(fs->groups[i]);
        fs->group_count = 0;
        fs->last_group = NULL;
    }
    g = calloc(1, sizeof(*g));
    if (!g)
        return -ENOMEM;
    g->shape = *s;
    g->shape.mesh.scene.packed_background_argb = 0;
    g->key_words = words;
    memcpy(g->key, key, words * 4u);
    if (m->uniform_word_count)
        memcpy(g->uniforms, m->uniforms, m->uniform_word_count * 4u);
    g->shape.mesh.scene.foreground.vertices = NULL;
    g->shape.mesh.scene.foreground.indices = NULL;
    g->shape.mesh.scene.foreground.vertex_count = g->shape.mesh.scene.foreground.index_count = 0;
    g->shape.mesh.scene.foreground.uniforms = m->uniform_word_count ? g->uniforms : NULL;
    g->inputs = m->interpolation != SGX535_WINDOW_MESH_NO_INPUT;
    g->flat = m->interpolation == SGX535_VARYING_FLAT_REPLICATED;
    g->stride = g->inputs ? 32u : 16u;
    g->normalized = m->profile == SGX535_WINDOW_MESH_PROFILE;
    g->clip = m->version == SGX535_WINDOW_MESH_CLIP_VERSION;
    g->gpu_flat = gpu_flat;
    fs->groups[fs->group_count++] = g;
    *out = fs->last_group = g;
    return 0;
}

/* The group the last prepare resolved for a draw of SHAPE (and GPU_FLAT), once; else NULL. The
 * frame state is then w->fs. */
static struct group *poulsback_frame_resolved(struct poulsback_frame_writer *w,
                                              const poulsback_frame_shape *s, bool gpu_flat)
{
    for (uint32_t i = w->resolved_next; w->prepared && i < w->resolved_count; i++)
        if (w->resolved[i].shape == s && w->resolved[i].gpu_flat == gpu_flat) {
            w->resolved[i].shape = NULL;
            while (w->resolved_next < w->resolved_count && !w->resolved[w->resolved_next].shape)
                w->resolved_next++;
            return w->resolved[i].g;
        }
    return NULL;
}

/* The frame state and the group of a draw of SHAPE (and GPU_FLAT): the one the last prepare
 * resolved, else found or made now. 0, -EOPNOTSUPP when the shape belongs to another frame state
 * than the open frame's, -ENOMEM when the groups are full, or the errno of the state or group
 * lookup. */
int poulsback_frame_group_for(struct poulsback_frame_writer *w, const poulsback_frame_shape *s,
                              bool gpu_flat, struct state **fs, struct group **g)
{
    int ret = 0;
    *g = poulsback_frame_resolved(w, s, gpu_flat);
    if (*g) {
        *fs = w->fs;
        return 0;
    }
    ret = poulsback_frame_state_get(w, s, fs);
    if (!ret && w->fs && *fs != w->fs)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    if (!ret)
        ret = poulsback_frame_group_get(w, *fs, s, gpu_flat, true, g);
    return ret ? POULSBACK_REFUSED(ret > 0 ? -ENOMEM : ret) : 0;
}

struct one {
    struct sgx535_depth_window_mesh_ordered *source;
    const struct sgx535_depth_window_mesh_ordered_view *view;
    poulsback_frame_shape request;
    struct sgx535_window_mesh_vertex vertices[3];
    uint32_t indices[3];
};
/* G's shape as a frame of one triangle, built by the ordered constructor. */
static int one_create(const struct group *g, bool f32, struct one *o)
{
    struct sgx535_window_mesh_request *m = &o->request.mesh.scene.foreground;
    uint32_t bytes;
    void *scratch;
    int ret;
    memset(o, 0, sizeof(*o));
    o->request = g->shape;
    for (unsigned i = 0; i < 3; i++) {
        o->vertices[i].window_xyz_reciprocal_w[0] = i == 1 ? 0x3f800000u : 0;
        o->vertices[i].window_xyz_reciprocal_w[1] = i == 2 ? 0x3f800000u : 0;
        o->vertices[i].window_xyz_reciprocal_w[3] = 0x3f800000u;
        o->indices[i] = i;
    }
    m->vertices = o->vertices;
    m->indices = o->indices;
    m->vertex_count = m->index_count = 3;
    ret = sgx535_depth_window_mesh_ordered_workspace(&o->request, 1, &bytes);
    if (ret)
        return POULSBACK_REFUSED(ret);
    scratch = malloc(bytes);
    if (!scratch)
        return -ENOMEM;
    ret = sgx535_depth_window_mesh_ordered_create(&o->request, 1, f32, &o->source, scratch, bytes);
    free(scratch);
    if (ret)
        return POULSBACK_REFUSED(ret);
    o->view = sgx535_depth_window_mesh_ordered_view(o->source);
    return o->view ? 0 : POULSBACK_REFUSED(-EINVAL);
}
static void one_destroy(struct one *o)
{
    sgx535_depth_window_mesh_ordered_destroy(o->source);
}
/* The section of V holding R's target, or UINT32_MAX. */
static uint32_t target_section(const struct sgx535_depth_window_mesh_ordered_view *v,
                               const struct sgx535_task_packet_reloc *r)
{
    for (uint32_t i = 0; i < v->section_count; i++) {
        const struct sgx535_window_mesh_section *s = &v->sections[i];
        if (s->role == r->role && r->resource_byte_offset >= s->resource_byte_offset &&
            r->resource_byte_offset - s->resource_byte_offset <= s->byte_count &&
            r->span_bytes <= s->byte_count - (r->resource_byte_offset - s->resource_byte_offset))
            return i;
    }
    return UINT32_MAX;
}

static int state_buffers(struct poulsback_frame_writer *w, struct state *fs,
                         const struct sgx535_depth_window_mesh_ordered_view *v)
{
    for (unsigned i = 0; i < FS_BOS; i++) {
        uint64_t need = page_up(v->requirements[i].minimum_bytes);
        int ret;
        /* The bind places the state's background code here too (unused). */
        for (uint32_t b = 0; i != FS_VERTICES && b < v->background.section_count; b++) {
            const struct sgx535_background_section *s = &v->background.sections[b];
            unsigned role = s->role == SGX535_BACKGROUND_USE   ? FS_USE_FRAGMENT
                            : s->role == SGX535_BACKGROUND_PDS ? FS_PDS
                                                               : FS_BOS;
            if (role == i && need < page_up((uint64_t)s->resource_offset + s->byte_count))
                need = page_up((uint64_t)s->resource_offset + s->byte_count);
        }
        /* The SRCSEL copies of the event's PIXELBE pair follow the last byte the bind places
         * (state_copy and background_copy write only these sections), so they share the sections'
         * last page whenever 48 bytes are left in it. */
        if (i == FS_USE_FRAGMENT) {
            uint64_t end = 0;
            for (uint32_t s = 0; s < v->section_count; s++)
                if (v->sections[s].role == FS_USE_FRAGMENT &&
                    end < (uint64_t)v->sections[s].resource_byte_offset + v->sections[s].byte_count)
                    end = (uint64_t)v->sections[s].resource_byte_offset + v->sections[s].byte_count;
            for (uint32_t b = 0; b < v->background.section_count; b++)
                if (v->background.sections[b].role == SGX535_BACKGROUND_USE &&
                    end < (uint64_t)v->background.sections[b].resource_offset +
                              v->background.sections[b].byte_count)
                    end = (uint64_t)v->background.sections[b].resource_offset +
                          v->background.sections[b].byte_count;
            end = (end + 15u) & ~UINT64_C(15);
            if (end + EVENT_SRCSELS * 16u > UINT32_MAX)
                return POULSBACK_REFUSED(-EOPNOTSUPP);
            fs->srcsel_at = (uint32_t)end;
            if (need < page_up(end + EVENT_SRCSELS * 16u))
                need = page_up(end + EVENT_SRCSELS * 16u);
        }
        ret = state_alloc(w, fs, fs_class[i], need, &fs->bo[i]);
        if (ret)
            return ret;
    }
    return 0;
}
static void state_binding(const struct state *fs,
                          const struct sgx535_depth_window_mesh_ordered_view *v,
                          struct sgx535_depth_window_mesh_binding *b)
{
    const struct sgx535_task_requirement *q = v->requirements;
    struct sgx535_window_mesh_binding *scene = &b->scene;
    static const struct {
        unsigned role;
        uint32_t va;
    } kernel_roles[] = {{SGX535_TASK_SCENE, SCENE_VA},
                        {SGX535_TASK_TARGET, TARGET_STAND_IN},
                        {SGX535_TASK_DPM_TABLES, TABLES_VA}}; /* sized by their requirement */
    memset(b, 0, sizeof(*b));
    scene->epoch = 1;
    for (unsigned i = 0; i < 4; i++)
        scene->roles[i] = (struct sgx535_task_launch_role){fs->bo[i].handle, fs->bo[i].gpu_va,
                                                           fs->bo[i].size, q[i].access, 0};
    for (unsigned i = 0; i < sizeof(kernel_roles) / sizeof(kernel_roles[0]); i++) {
        const unsigned role = kernel_roles[i].role;
        scene->roles[role] =
            (struct sgx535_task_launch_role){KERNEL_STORAGE | role, kernel_roles[i].va,
                                             page_up(q[role].minimum_bytes), q[role].access, 0};
    }
    scene->roles[SGX535_TASK_DPM_PARAMETERS] =
        (struct sgx535_task_launch_role){KERNEL_STORAGE | SGX535_TASK_DPM_PARAMETERS, PARAMETER_VA,
                                         PARAMETER_BYTES, q[SGX535_TASK_DPM_PARAMETERS].access, 0};
    scene->bank_index[0] = code_bank(fs->bo[FS_USE_VERTEX].gpu_va, 0);
    scene->bank_index[1] = code_bank(fs->bo[FS_USE_FRAGMENT].gpu_va, 1);
    b->background = (struct sgx535_background_binding){
        .epoch = 1,
        .parameter_storage_id = KERNEL_STORAGE | SGX535_TASK_DPM_PARAMETERS,
        .fragment_bank_index = scene->bank_index[1],
        .pds_exec_base = PDS_EXEC_BASE,
        .bif_3d_req_base = PARAMETER_VA,
        .parameter_va = PARAMETER_VA,
        .parameter_bytes = PARAMETER_BYTES,
        .resources = {{fs->bo[FS_USE_FRAGMENT].handle, fs->bo[FS_USE_FRAGMENT].gpu_va,
                       fs->bo[FS_USE_FRAGMENT].size, SGX535_BACKGROUND_USE,
                       SGX535_TASK_ACCESS_READ},
                      {fs->bo[FS_PDS].handle, fs->bo[FS_PDS].gpu_va, fs->bo[FS_PDS].size,
                       SGX535_BACKGROUND_PDS, SGX535_TASK_ACCESS_READ},
                      {KERNEL_STORAGE | 9u, BACKGROUND_STAND_IN, 4096, SGX535_BACKGROUND_RASTGEOM,
                       SGX535_TASK_ACCESS_READ}}};
    b->depth = (struct sgx535_depth_window_mesh_owner){
        KERNEL_STORAGE | 8u, DEPTH_STAND_IN, page_up(v->depth.allocation_bytes),
        SGX535_TASK_ACCESS_READ | SGX535_TASK_ACCESS_WRITE, 0};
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

static int state_copy(struct state *fs, const struct sgx535_depth_window_mesh_ordered_bound_view *b)
{
    const struct sgx535_depth_window_mesh_ordered_view *v = b->source;
    for (uint32_t i = 0; i < v->section_count; i++) {
        const struct sgx535_window_mesh_section *s = &v->sections[i];
        if (s->source || s->role > SGX535_TASK_VERTEX_DATA || s->byte_offset > b->byte_count ||
            s->byte_count > b->byte_count - s->byte_offset ||
            s->resource_byte_offset + (uint64_t)s->byte_count > fs->bo[s->role].size)
            return POULSBACK_REFUSED(-EOPNOTSUPP);
        poulsback_frame_put(&fs->bo[s->role], s->resource_byte_offset, b->bytes + s->byte_offset,
                            s->byte_count);
    }
    return 0;
}
/* The code stage equals what engine bring-up programmed: PDS_EXEC_BASE and each window's vertex and
 * pixel code bank. */
static int check_code_stage(const struct sgx535_task_launch_stage_plan *p,
                            const struct sgx535_window_mesh_binding *b)
{
    for (uint32_t i = 0; i < p->count; i++) {
        const struct sgx535_engine121_action *a = &p->actions[i];
        bool ok = a->kind == SGX535_ENGINE121_WRITE && !p->unknown_value_masks[i] &&
                  a->offset == 0xab8 && a->value == PDS_EXEC_BASE;
        for (uint32_t dm = 0; !ok && dm < 2; dm++) {
            uint32_t win = (b->bank_index[dm] - 3u - dm) / 2u, base = CODE_VA + win * 0x80000u;
            struct sgx535_use_code_bank_input in = {base, 8, base, b->bank_index[dm], dm};
            struct sgx535_use_code_bank_projection bank;
            ok = a->kind == SGX535_ENGINE121_WRITE && !p->unknown_value_masks[i] &&
                 sgx535_use_code_bank_project(&in, &bank) == SGX535_USE_CODE_BANK_OK &&
                 a->offset == bank.register_offset_bytes && a->value == bank.register_word;
        }
        if (!ok)
            return POULSBACK_REFUSED(-EOPNOTSUPP);
    }
    return 0;
}
/* A launch stage as SUBMIT registers: the TA stream and the pixel event are the slot's (bo set per
 * frame), the depth bases the frame's depth buffer and BGOBJTAG each job's background object;
 * everything else a plain value the kernel checks. */
static int state_regs(struct state *fs, const struct sgx535_task_launch_stage_plan *p, bool raster,
                      struct poulsback_submit_reg *out, uint32_t *count)
{
    uint32_t *late = raster ? &fs->event_reg : &fs->ta_stream_reg;
    if (p->count > POULSBACK_SUBMIT_MAX_REGS)
        return POULSBACK_REFUSED(-E2BIG);
    *late = UINT32_MAX;
    for (uint32_t i = 0; i < p->count; i++) {
        const struct sgx535_engine121_action *a = &p->actions[i];
        struct poulsback_submit_reg r = {a->offset, a->value, 0, 0};
        if (a->kind != SGX535_ENGINE121_WRITE || p->unknown_value_masks[i])
            return POULSBACK_REFUSED(-EOPNOTSUPP);
        if (!raster && a->offset == 0x238) {
            fs->ta_stream_reg = i;
            r.value = 0;
        } else if (raster && a->offset == 0xa5c) {
            fs->event_reg = i;
            r.value = 0;
        } else if (raster && (a->offset == 0xcb0 || (a->offset >= 0x484 && a->offset <= 0x490))) {
            uint32_t mask = a->offset == 0xcb0 ? 0xf0000000u : 0x0ffffff0u;
            if (POULSBACK_SELFCHECK && a->value != (DEPTH_STAND_IN & mask))
                return POULSBACK_REFUSED(-EINVAL);
            fs->depth_regs |= 1u << i;
            r.value = 0;
        } else if (raster && a->offset == 0x4c4) {
            r.value = 0;
        }
        out[i] = r;
    }
    *count = p->count;
    return *late == UINT32_MAX ? POULSBACK_REFUSED(-EOPNOTSUPP) : 0;
}
/* The copies of the event's two PIXELBE messages (16 bytes at PAIR_AT of FS_USE_FRAGMENT) whose
 * final emit selects SRCSEL 1..3: sideband bits 8:6 are bits 5:3 of that message's high word
 * (sgx535_pixel_event.c), zero in the program itself. */
static int state_srcsels(struct state *fs, uint32_t pair_at)
{
    const uint8_t *use = fs->bo[FS_USE_FRAGMENT].map;
    if ((uint64_t)pair_at + 16u > fs->srcsel_at || (ld32(use + pair_at + 12) >> 3 & 7u))
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    for (uint32_t s = 1; s <= EVENT_SRCSELS; s++) {
        uint8_t copy[16];
        memcpy(copy, use + pair_at, sizeof(copy));
        st32(copy + 12, ld32(copy + 12) | s << 3);
        poulsback_frame_put(&fs->bo[FS_USE_FRAGMENT], fs->srcsel_at + (s - 1u) * 16u, copy,
                            sizeof(copy));
    }
    return 0;
}
/* The pixel event and PBE state, copied per frame: the PBE word names the
 * target, the event program the PBE copy. Nothing else may refer to either. */
static int state_event(struct state *fs,
                       const struct sgx535_depth_window_mesh_ordered_bound_view *b)
{
    const struct sgx535_depth_window_mesh_ordered_view *v = b->source;
    const struct sgx535_window_mesh_section *event = &v->sections[v->event_pds_section],
                                            *pbe = NULL;
    uint32_t pbe_section = UINT32_MAX, targets = 0, pair_at = UINT32_MAX;
    for (uint32_t i = 0; i < v->section_count; i++)
        if (v->sections[i].kind == SGX535_PACKET_PBE_STATE)
            pbe = &v->sections[pbe_section = i];
        else if (v->sections[i].kind == SGX535_PACKET_EVENT_USE)
            pair_at = v->sections[i].resource_byte_offset + 16u; /* after the PTOFF task */
    if (!pbe || pbe->byte_count != PBE_BYTES || event->byte_count > EVENT_BYTES)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    memcpy(fs->event, b->bytes + event->byte_offset, event->byte_count);
    memcpy(fs->pbe, b->bytes + pbe->byte_offset, PBE_BYTES);
    fs->event_bytes = event->byte_count;
    for (uint32_t i = 0; i < v->relocation_count; i++) {
        const struct sgx535_task_packet_reloc *r = &v->relocations[i];
        uint32_t t = r->role == SGX535_TASK_TARGET ? UINT32_MAX : target_section(v, r);
        if (r->role == SGX535_TASK_USE_FRAGMENT && r->section == v->event_pds_section &&
            r->resource_byte_offset == pair_at) {
            if (fs->event_uses == 3u)
                return POULSBACK_REFUSED(-EOPNOTSUPP);
            fs->event_use[fs->event_uses++] = (struct late){*r, r->section_byte_offset, 0, 0};
        } else if (r->role == SGX535_TASK_TARGET) {
            if (r->section != pbe_section || targets++)
                return POULSBACK_REFUSED(-EOPNOTSUPP);
            fs->pbe_target = *r;
            fs->pbe_target_at = r->section_byte_offset;
        } else if (t == pbe_section || t == v->event_pds_section) {
            if (r->section != v->event_pds_section || t != pbe_section || fs->event_pbes == LATES)
                return POULSBACK_REFUSED(-EOPNOTSUPP);
            fs->event_pbe[fs->event_pbes++] = (struct late){
                *r, r->section_byte_offset, r->resource_byte_offset - pbe->resource_byte_offset, 0};
        }
    }
    if (targets != 1 || fs->event_uses != 3u)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    return state_srcsels(fs, pair_at);
}
/* The terminate PDS program and record, and the two addresses a region frame's copy of them moves
 * (struct state). The record's tile box starts at the origin: a copy ORs its start in. A state
 * whose terminate does not match keeps term_pds_bytes 0, and its region frames render every tile
 * from the origin. */
static void state_terminate(struct state *fs,
                            const struct sgx535_depth_window_mesh_ordered_bound_view *b)
{
    const struct sgx535_depth_window_mesh_ordered_view *v = b->source;
    const uint32_t trailer = TA_VIEW_HEADER + TA_ENTRY;
    uint32_t pds = UINT32_MAX, term = UINT32_MAX, found = 0;
    fs->term_pds_bytes = 0;
    for (uint32_t i = 0; i < v->section_count; i++)
        if (v->sections[i].kind == SGX535_PACKET_TERMINATE_PDS)
            pds = i;
        else if (v->sections[i].kind == SGX535_PACKET_TERMINATE_STATE)
            term = i;
    if (pds == UINT32_MAX || term == UINT32_MAX || v->sections[pds].byte_count > TASK_PDS_BYTES ||
        v->sections[term].byte_count != sizeof(fs->term))
        return;
    memcpy(fs->term_pds, b->bytes + v->sections[pds].byte_offset, v->sections[pds].byte_count);
    memcpy(fs->term, b->bytes + v->sections[term].byte_offset, sizeof(fs->term));
    for (uint32_t i = 0; i < v->relocation_count; i++) {
        const struct sgx535_task_packet_reloc *r = &v->relocations[i];
        const uint32_t t = target_section(v, r);
        if (r->section == pds && t == term &&
            r->resource_byte_offset == v->sections[term].resource_byte_offset) {
            fs->term_record = (struct late){*r, r->section_byte_offset, 0, 0};
            found |= 1u;
        } else if (r->section == v->ta_stream_section && t == pds &&
                   r->resource_byte_offset == v->sections[pds].resource_byte_offset &&
                   r->section_byte_offset >= trailer &&
                   r->section_byte_offset + 4u <= trailer + TA_TRAILER) {
            fs->term_trailer = (struct late){*r, r->section_byte_offset - trailer, 0, 0};
            found |= 2u;
        }
    }
    if (found == 3u && ld32(fs->term) == TERMINATE_WORD && !(ld32(fs->term + 4) & TERM_START))
        fs->term_pds_bytes = v->sections[pds].byte_count;
}
/* A frame's stream header from one of the view's entries: its INDEXLIST (STATE, then word 0 with
 * IDXPRES2 and IDXPRES45 and no IDXPRES3) with IDXPRES3 set and the WRAPCOUNT word after word 2
 * (TA_WRAP). */
static bool ta_header_build(uint8_t out[TA_HEADER], const uint8_t *entry)
{
    uint32_t list = ld32(entry + TA_COUNT);
    if (ld32(entry) >> 30 != 1 || list >> 30 != 2 || (list >> 22 & 7u) != 5u)
        return false;
    memcpy(out, entry, TA_WRAP_AT);
    st32(out + TA_COUNT, list | INDEXLIST_PRES3);
    st32(out + TA_WRAP_AT, INDEXLIST_WRAPCOUNT);
    memcpy(out + TA_WRAP_AT + TA_WRAP, entry + TA_WRAP_AT, TA_ENTRY - TA_WRAP_AT);
    return true;
}
/* FS's words, from G's shape as a bound frame of one draw. */
static int state_build(struct poulsback_frame_writer *w, struct state *fs, const struct group *g,
                       bool f32)
{
    static const struct sgx535_engine121_action engine_isp_reset[2] = {
        {SGX535_ENGINE121_WRITE, 0x80, 0x20, 0}, {SGX535_ENGINE121_WRITE, 0x80, 0, 0}};
    struct sgx535_depth_window_mesh_ordered_bind_sizes sizes;
    struct sgx535_depth_window_mesh_binding binding;
    struct sgx535_depth_window_mesh_ordered_bound *bound = NULL;
    const struct sgx535_depth_window_mesh_ordered_bound_view *b = NULL;
    const struct sgx535_window_mesh_section *ta;
    struct one *o = calloc(1, sizeof(*o));
    void *scratch = NULL;
    int ret = o ? one_create(g, f32, o) : -ENOMEM;
    if (!ret)
        ret = state_buffers(w, fs, o->view);
    if (!ret) {
        state_binding(fs, o->view, &binding);
        ret = sgx535_depth_window_mesh_ordered_bind_sizes(&o->request, 1, &sizes);
        if (ret)
            ret = POULSBACK_REFUSED(ret);
    }
    if (!ret && !(scratch = malloc(sizes.workspace_bytes)))
        ret = -ENOMEM;
    if (!ret) {
        ret = sgx535_depth_window_mesh_ordered_bind(&o->request, 1, o->source, &binding, &bound,
                                                    scratch, sizes.workspace_bytes);
        if (ret)
            ret = POULSBACK_REFUSED(ret);
        else
            b = sgx535_depth_window_mesh_ordered_bound_view(bound);
    }
    free(scratch);
    if (!ret && !b)
        ret = POULSBACK_REFUSED(-EOPNOTSUPP);
    /* The constructor's ISP reset and code stage equal engine bring-up's. */
    if (!ret && POULSBACK_SELFCHECK &&
        (b->reset_actions != 2 ||
         memcmp(b->required_isp_reset, engine_isp_reset, sizeof(engine_isp_reset))))
        ret = POULSBACK_REFUSED(-EOPNOTSUPP);
    if (!ret && POULSBACK_SELFCHECK)
        ret = check_code_stage(&b->stages[SGX535_TASK_LAUNCH_CODE], &b->binding.scene);
    if (!ret)
        ret = state_copy(fs, b);
    if (!ret)
        ret = state_event(fs, b);
    if (!ret)
        state_terminate(fs, b);
    if (!ret)
        ret = state_regs(fs, &b->stages[SGX535_TASK_LAUNCH_TA], false, fs->ta, &fs->ta_count);
    if (!ret)
        ret = state_regs(fs, &b->stages[SGX535_TASK_LAUNCH_RASTER], true, fs->raster,
                         &fs->raster_count);
    if (!ret) {
        ta = &b->source->sections[b->source->ta_stream_section];
        if (ta->byte_count != TA_VIEW_HEADER + TA_ENTRY + TA_TRAILER ||
            !ta_header_build(fs->ta_mask, b->bytes + ta->byte_offset) ||
            !ta_header_build(fs->ta_clear, b->bytes + ta->byte_offset + TA_DEPTH_CLEAR))
            ret = POULSBACK_REFUSED(-EOPNOTSUPP);
        else
            memcpy(fs->ta_trailer, b->bytes + ta->byte_offset + TA_VIEW_HEADER + TA_ENTRY,
                   TA_TRAILER);
    }
    if (!ret) {
        fs->source = o->source;
        fs->view = o->view;
        fs->depth_bytes = page_up(o->view->depth.allocation_bytes);
        fs->built = true;
    } else {
        /* Nothing of a failed build stays: a retry may start from another
         * group, whose minimum sizes are larger. */
        if (o)
            one_destroy(o);
        for (unsigned i = 0; i < FS_BOS; i++)
            if (fs->bo[i].handle)
                state_bo_free(w, fs_class[i], &fs->bo[i]);
        memset(fs->bo, 0, sizeof(fs->bo));
        fs->event_pbes = 0;
        fs->event_uses = 0;
    }
    sgx535_depth_window_mesh_ordered_bound_destroy(bound);
    free(o);
    return ret;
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
struct placement {
    const struct poulsback_frame_bo *bo;
    uint32_t offset;
    bool placed;
};
/* The VA of R's target in TEMPLATE (whose sections are placed as P), or a
 * late kind: the draw's vertices or its vertex PDS. */
static int template_target(struct state *fs, const struct sgx535_depth_window_mesh_ordered_view *v,
                           const struct placement *p, struct poulsback_frame_writer *w,
                           const struct sgx535_task_packet_reloc *r, uint64_t *va,
                           const struct poulsback_frame_bo **owner, int *late, uint32_t *delta)
{
    uint32_t t = target_section(v, r);
    const struct sgx535_window_mesh_section *s;
    *late = -1;
    if (t == UINT32_MAX)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    s = &v->sections[t];
    *delta = r->resource_byte_offset - s->resource_byte_offset;
    if (s->kind == SGX535_PACKET_VERTICES) {
        if (*delta)
            return POULSBACK_REFUSED(-EOPNOTSUPP);
        *late = LATE_VERTICES;
    } else if (s->kind == SGX535_PACKET_INDICES) {
        if (*delta != FOREGROUND_INDICES)
            return POULSBACK_REFUSED(-EOPNOTSUPP);
        *owner = &w->indices;
        *va = w->indices.gpu_va;
    } else if (s->kind == SGX535_PACKET_VERTEX_PDS) {
        if (*delta)
            return POULSBACK_REFUSED(-EOPNOTSUPP);
        *late = LATE_VERTEX_PDS;
    } else if (p[t].placed) {
        *owner = p[t].bo;
        *va = p[t].bo->gpu_va + p[t].offset + *delta;
    } else {
        /* A frame section: the state's own copy, which must be the same. */
        const struct sgx535_depth_window_mesh_ordered_view *f = fs->view;
        const struct sgx535_window_mesh_section *c = t < f->section_count ? &f->sections[t] : NULL;
        if (!c || t == f->ta_stream_section || c->kind != s->kind || c->role != s->role ||
            c->byte_count != s->byte_count ||
            memcmp(f->bytes + c->byte_offset, v->bytes + s->byte_offset, s->byte_count))
            return POULSBACK_REFUSED(-EOPNOTSUPP);
        *owner = &fs->bo[c->role];
        *va = fs->bo[c->role].gpu_va + c->resource_byte_offset + *delta;
    }
    return 0;
}
static int template_build(struct poulsback_frame_writer *w, struct state *fs, struct group *g,
                          bool f32)
{
    struct template *t = &g->t[f32];
    struct one *o = calloc(1, sizeof(*o));
    struct placement p[SGX535_DEPTH_WINDOW_MESH_SECTIONS + 2u] = {{0}};
    const struct sgx535_depth_window_mesh_ordered_view *v;
    uint32_t vertex_pds = UINT32_MAX;
    uint8_t buffer[4096];
    int ret = o ? one_create(g, f32, o) : -ENOMEM;
    if (ret)
        goto done;
    v = o->view;
    if (v->section_count > SGX535_DEPTH_WINDOW_MESH_SECTIONS + 2u ||
        v->sections[v->ta_stream_section].byte_count != TA_VIEW_HEADER + TA_ENTRY + TA_TRAILER) {
        ret = POULSBACK_REFUSED(-EOPNOTSUPP);
        goto done;
    }
    memset(t, 0, sizeof(*t));
    /* Place the draw's programs; a vertex USE program equal to the state's
     * stays shared (ordered_own_vertex_use). */
    for (uint32_t i = 0; i < v->section_count; i++) {
        const struct sgx535_window_mesh_section *s = &v->sections[i];
        const struct sgx535_window_mesh_section *c = &fs->view->sections[i];
        bool own = sgx535_depth_window_mesh_ordered_draw_section(v, i);
        unsigned which;
        if (s->kind == SGX535_PACKET_VERTEX_USE && i < fs->view->section_count &&
            i != fs->view->ta_stream_section)
            own =
                c->kind != s->kind || c->byte_count != s->byte_count ||
                memcmp(fs->view->bytes + c->byte_offset, v->bytes + s->byte_offset, s->byte_count);
        if (s->kind == SGX535_PACKET_VERTEX_PDS)
            vertex_pds = i;
        if (!own || s->kind == SGX535_PACKET_VERTICES || s->kind == SGX535_PACKET_INDICES ||
            s->kind == SGX535_PACKET_VERTEX_PDS)
            continue;
        which = s->role == SGX535_TASK_PDS            ? ARENA_PDS
                : s->role == SGX535_TASK_USE_VERTEX   ? ARENA_USE_VERTEX
                : s->role == SGX535_TASK_USE_FRAGMENT ? ARENA_USE_FRAGMENT
                                                      : ARENAS;
        if (which == ARENAS || s->byte_count > sizeof(buffer)) {
            ret = POULSBACK_REFUSED(-EOPNOTSUPP);
            goto done;
        }
        ret = arena_place(w, fs, which, s->byte_count, s->alignment, &p[i].bo, &p[i].offset);
        if (ret)
            goto done;
        p[i].placed = true;
    }
    if (vertex_pds == UINT32_MAX || v->sections[vertex_pds].byte_count < VERTEX_PDS_DRAW) {
        ret = POULSBACK_REFUSED(-EOPNOTSUPP);
        goto done;
    }
    for (uint32_t i = 0; i <= v->section_count; i++) {
        bool entry = i == v->section_count, pds = i == vertex_pds;
        const struct sgx535_window_mesh_section *s = &v->sections[entry ? v->ta_stream_section : i];
        uint32_t base = entry ? TA_VIEW_HEADER : 0, bytes = entry ? TA_ENTRY
                                                            : pds ? VERTEX_PDS_DRAW
                                                                  : s->byte_count;
        uint8_t *out = entry ? t->entry : pds ? t->vertex_pds : buffer;
        if (!entry && !pds && !p[i].placed)
            continue;
        memcpy(out, v->bytes + s->byte_offset + base, bytes);
        for (uint32_t k = 0; k < v->relocation_count; k++) {
            const struct sgx535_task_packet_reloc *r = &v->relocations[k];
            const struct poulsback_frame_bo *owner = NULL;
            uint64_t va = 0;
            uint32_t delta, at;
            int late;
            if (r->section != (entry ? v->ta_stream_section : i) || r->section_byte_offset < base ||
                r->section_byte_offset - base >= bytes)
                continue;
            at = r->section_byte_offset - base;
            ret = template_target(fs, v, p, w, r, &va, &owner, &late, &delta);
            if (ret)
                goto done;
            if (late >= 0) {
                uint32_t *n = entry ? &t->entry_lates : &t->vertex_pds_lates;
                struct late *l = entry ? t->entry_late : t->vertex_pds_late;
                if (*n == LATES || (!entry && !pds) || (entry && late != LATE_VERTEX_PDS) ||
                    (pds && late != LATE_VERTICES)) {
                    ret = POULSBACK_REFUSED(-EOPNOTSUPP);
                    goto done;
                }
                l[(*n)++] = (struct late){*r, at, delta, (uint32_t)late};
            } else if (!relocate(out, at, r, va, owner)) {
                ret = POULSBACK_REFUSED(-EINVAL);
                goto done;
            }
        }
        /* A GPU draw's flat colour: the fragment PDS's iteration (DOUTI
         * FLATSHADE 27:26) takes vertex 2, as INDEXLIST and the MTE do. */
        if (!entry && !pds && g->gpu_flat && s->kind == SGX535_PACKET_FRAGMENT_PDS) {
            uint32_t iterate = bytes >= 40u ? ld32(buffer + 36) : 0;
            if (iterate != 0x0fd0a00fu && iterate != 0x0fd0000fu) {
                ret = POULSBACK_REFUSED(-EOPNOTSUPP);
                goto done;
            }
            st32(buffer + 36, (iterate & ~0x0c000000u) | 0x08000000u);
        }
        if (!entry && !pds)
            poulsback_frame_put(p[i].bo, p[i].offset, buffer, bytes);
    }
    /* INDEXLIST's count: the one triangle's 3 indices here. */
    t->count_base = ld32(t->entry + TA_COUNT) - 3u;
    if ((ld32(t->entry + TA_COUNT) & 0x3fffu) != 3u || t->entry_lates != 1 ||
        t->vertex_pds_lates != 1 || ld32(t->entry + TA_LIST_W2) >> 28 ||
        ld32(t->entry + TA_LIST_W4) >> 28 || (ld32(t->entry + TA_LIST_W5) >> 23 & 3u)) {
        ret = POULSBACK_REFUSED(-EOPNOTSUPP);
        goto done;
    }
    {
        /* The output vertex is the input stride: 16 B (position) or 32 B (position and colour). */
        const uint32_t size = g->stride / 16u;
        const uint32_t partsize = CPU_PARTITION_DWORDS / (size * 4u) - 1u;
        const uint32_t advance = partsize < CPU_ADVANCE_MAX ? partsize : CPU_ADVANCE_MAX;
        st32(t->entry + TA_LIST_W2, ld32(t->entry + TA_LIST_W2) | CPU_INSTANCES << 28);
        st32(t->entry + TA_LIST_W4, ld32(t->entry + TA_LIST_W4) | partsize << 28);
        st32(t->entry + TA_LIST_W5,
             (ld32(t->entry + TA_LIST_W5) & ~(0x7fu << 25)) | size << 25 | advance << 23);
    }
    t->built = true;
done:
    if (o)
        one_destroy(o);
    free(o);
    return ret;
}

/* A reservation changes caches only. Templates are recycled only while the frame has no draws. */
int poulsback_frame_prepare(struct poulsback_frame_writer *w, const struct poulsback_frame_space *s,
                            const struct poulsback_frame_prepare *in, uint32_t count)
{
    struct group *groups[POULSBACK_FRAME_MAX_DRAWS];
    bool f32 = w->f32;
    struct poulsback_frame_space planned;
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
    /* Room up front for COUNT new groups when COUNT is within GROUPS; past it, only the first item
     * may reset (poulsback_frame_group_get), and more new groups than GROUPS do not fit. */
    if (!w->draw_count && !w->prepared && count <= GROUPS && fs->group_count > GROUPS - count) {
        e = state_reset_templates(w, fs);
        if (e)
            return e;
        for (uint32_t i = 0; i < fs->group_count; ++i)
            free(fs->groups[i]);
        fs->group_count = 0;
        fs->last_group = NULL;
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (!state_is(fs, in[i].shape))
            return -EOPNOTSUPP;
        e = poulsback_frame_group_get(w, fs, in[i].shape, in[i].gpu_flat, !i, &groups[i]);
        if (e)
            return e;
        f32 |= in[i].f32;
    }
    e = !fs->built ? state_build(w, fs, groups[0], f32) : 0;
    bool reset = false;
    /* earlier draws of a prepared frame of the same kind have their templates */
    for (uint32_t i = w->prepared && f32 == w->prepared_f32 ? w->draw_count : 0;
         !e && i < w->draw_count + count; ++i) {
        struct group *g = i < w->draw_count ? w->draws[i].g : groups[i - w->draw_count];
        if (f32 && !g->normalized)
            return -EOPNOTSUPP;
        if (!g->t[f32].built)
            e = template_build(w, fs, g, f32);
        if (e == POULSBACK_PREPARE_NO_FIT && !w->draw_count && !w->prepared && !reset) {
            reset = true;
            e = state_reset_templates(w, fs);
            i = UINT32_MAX;
        }
    }
    if (!e && !quick)
        e = poulsback_frame_programs_prepare(w, &planned);
    if (!e) {
        w->fs = fs, w->prepared = true, w->prepared_f32 = f32;
        for (uint32_t i = 0; i < count; ++i)
            w->resolved[i].shape = in[i].shape, w->resolved[i].g = groups[i],
            w->resolved[i].gpu_flat = in[i].gpu_flat;
        w->resolved_count = count;
        w->resolved_next = 0;
        if (POULSBACK_SELFCHECK) {
            w->plan.draws = w->draw_count + count;
            w->plan.stream = w->vertex_bytes + planned.stream_bytes;
            w->plan.pds = w->gpu_pds_bytes + planned.gpu_pds_bytes;
            w->plan.places = w->places;
        }
        if (!w->clear_captured) {
            w->clear_argb = in[0].shape->mesh.scene.packed_background_argb;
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
    w->f32 = w->load = w->prepared = w->prepared_f32 = false;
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

/* geometry_build's domain: 0 <= v <= max, -0 allowed. */
static bool bounded(uint32_t v, uint32_t max)
{
    uint32_t magnitude = v & 0x7fffffffu;
    return magnitude <= max && (!(v >> 31) || !magnitude);
}
/* A finite CPU vertex, its colour in [0, 1] and a flat colour the provoking vertex's;
 * geometry_build's domain: a window position inside the target and, for a primary-colour draw, W of
 * 1. */
static bool cpu_vertex_valid(const struct group *g, const struct sgx535_window_mesh_request *m,
                             const struct poulsback_frame_vertices *in, uint32_t i)
{
    const uint32_t *p = in->window + (size_t)i * in->window_stride;
    const uint32_t clip_w = in->clip_w[(size_t)i * in->clip_stride];
    if (g->clip ? !finite(p[0]) || !finite(p[1]) || !finite(p[2]) || !finite(p[3])
                : !bounded(p[0], uint_f32(m->width)) || !bounded(p[1], uint_f32(m->height)) ||
                      !bounded(p[2], 0x3f800000u) || !p[3] || p[3] >= 0x7f800000u)
        return false;
    if (!g->inputs)
        return g->clip || (p[3] == 0x3f800000u && clip_w == 0x3f800000u);
    const uint32_t *c = in->rgba + (size_t)i * in->rgba_stride;
    for (unsigned k = 0; k < 4; k++)
        if (c[k] > 0x3f800000u)
            return false;
    return !g->flat || !(i % 3u) ||
           !memcmp(c, in->rgba + (size_t)(i - i % 3u) * in->rgba_stride, 16);
}
static int draw_cpu(struct poulsback_frame_writer *w, const poulsback_frame_shape *s,
                    const struct poulsback_frame_vertices *in)
{
    const struct sgx535_window_mesh_request *m = &s->mesh.scene.foreground;
    struct state *fs;
    struct group *g;
    struct draw x = {0};
    uint32_t bytes, words[8];
    uint8_t *dst;
    bool f32 = w->f32;
    int ret;
    if (!w->open || !in->count || in->count % 3u || !in->window || !in->clip_w)
        return POULSBACK_REFUSED(-EINVAL);
    if (m->order != SGX535_WINDOW_MESH_DEINDEXED || !m->width || !m->height || m->width > 2048 ||
        m->height > 2048)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    if (w->window_bytes > TA_WINDOW - WINDOW_CPU_DRAW)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    ret = poulsback_frame_group_for(w, s, false, &fs, &g);
    if (ret)
        return ret;
    if (w->prepared && !g->t[w->prepared_f32].built)
        return -EINVAL;
    /* the ISP record is stream data, so it goes before the vertices */
    if (in->isp_groups && (ret = poulsback_frame_cpu_state(w, in, &x)))
        return ret;
    bytes = in->count * g->stride;
    w->vertex_bytes = align(w->vertex_bytes, 16);
    if (w->vertex_bytes > w->vertices.size || bytes > w->vertices.size - w->vertex_bytes ||
        (g->inputs && !in->rgba))
        return POULSBACK_REFUSED(-E2BIG);
    dst = w->vertices.map + w->vertex_bytes;
    f32 |= g->inputs && !g->flat;
    for (uint32_t i = 0; i < in->count; i++) {
        const uint32_t *p = in->window + (size_t)i * in->window_stride;
        if (POULSBACK_SELFCHECK && !cpu_vertex_valid(g, m, in, i))
            return POULSBACK_REFUSED(-EOPNOTSUPP);
        memcpy(words, p, 16);
        if (g->inputs) {
            memcpy(words + 4, in->rgba + (size_t)i * in->rgba_stride, 16);
            f32 |= p[3] != 0x3f800000u || in->clip_w[(size_t)i * in->clip_stride] != 0x3f800000u;
        }
        memcpy(dst + (size_t)i * g->stride, words, g->stride);
    }
    w->fs = fs;
    if (w->prepared && f32 && !w->prepared_f32)
        return -EINVAL;
    w->f32 = f32;
    x.g = g, x.offset = w->vertex_bytes, x.count = in->count, x.pixel = in->isp_groups != 0;
    if (!w->clear_captured) {
        w->clear_argb = s->mesh.scene.packed_background_argb;
        w->clear_captured = true;
    }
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

/* Binds the physical row pitch on the job's own register copy. The cached template keeps its
 * logical extent and the attachment's store action (sgx535_depth_state.c: a fresh plane, stored); a
 * load adds the load bits. */
static int zls_bind(struct poulsback_submit_reg *r, uint32_t depth_width, bool load_previous)
{
    if (POULSBACK_SELFCHECK &&
        ((r->value & SGX535_ZLS_LOAD) || (r->value & SGX535_ZLS_STORE) != SGX535_ZLS_STORE))
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    if (depth_width > 4096u)
        return POULSBACK_REFUSED(-EOPNOTSUPP);
    if (depth_width)
        r->value = (r->value & ~SGX535_ZLS_EXTENT_MASK) | (((depth_width + 31u) & ~31u) / 16u - 1u)
                                                              << 8;
    if (load_previous)
        r->value |= SGX535_ZLS_LOAD;
    return 0;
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
    return !w->fs->no_depth && !depth->no_depth_store && (w->load || !c->load_scratch) &&
           (!c->load_scratch || !depth->no_depth_load) && c->scratch_handle != depth->handle &&
           c->scratch_handle != target->handle &&
           c->pitch >= (((depth->stride ? depth->stride / 4u : w->fs->width) + 31u) & ~31u) &&
           c->rows >= w->fs->height && c->scratch_size >= chain_bytes(c, c->stencil);
}

/* A chain job's ZLSCTL: F32Z on the scratch's side, the attachment's format on the other. A scratch
 * without a stencil plane has no stencil load or store on its side, which would read or write its
 * depth plane as stencil. */
static void chain_zls(struct poulsback_submit_reg *r, const struct poulsback_frame_depth_chain *c)
{
    uint32_t load = r->value >> 16 & 3u, store = r->value >> 18 & 3u, value = r->value;
    if (c->load_scratch) {
        load = SGX535_ZLS_F32Z;
        if (!c->stencil)
            value &= ~SGX535_ZLS_STENCIL_LOAD;
    }
    if (c->store_scratch) {
        store = SGX535_ZLS_F32Z;
        if (!c->stencil)
            value &= ~SGX535_ZLS_STENCIL_STORE;
    }
    r->value = (value & ~SGX535_ZLS_FORMATS) | sgx535_zls_formats(load, store);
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
static void chain_job(struct poulsback_frame_job *job, const struct state *fs,
                      const struct poulsback_frame_buffer *depth)
{
    const struct poulsback_frame_depth_chain *c = chain_of(depth);
    if (!c)
        return;
    job->bos[job->bo_count++] = (struct poulsback_submit_bo){
        c->scratch_handle, c->store_scratch ? POULSBACK_SUBMIT_BO_WRITE : 0};
    for (uint32_t i = 0; i < job->raster_count; i++) {
        if (job->raster[i].offset == ZLSCTL)
            chain_zls(&job->raster[i], c);
        if (fs->depth_regs & (1u << i))
            chain_base(&job->raster[i], c, job->bo_count, (uint32_t)chain_bytes(c, false));
    }
}

static struct sgx535_background_binding background_binding(const struct poulsback_frame_writer *w,
                                                           const struct poulsback_frame_bo *code,
                                                           const struct poulsback_frame_bo *object)
{
    return (struct sgx535_background_binding){
        .epoch = 1,
        .parameter_storage_id = KERNEL_STORAGE | SGX535_TASK_DPM_PARAMETERS,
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

/* The second emit's source 0 LINESTRIDE (25:16) of a twiddled target: its pitch is its width in
 * pixels, counted less one and in pairs (the field's alignment shift is 1). The template's
 * stride is the window seed's 128-byte pitch, which differs below 32 pixels (16 wide: 15). */
static uint32_t pbe_twiddled_linestride(uint32_t width)
{
    return ((width - 1u) >> 1) << 16;
}

static uint32_t level_width(const struct state *fs, const struct poulsback_frame_buffer *target)
{
    return target->level_width ? target->level_width : fs->width;
}
static uint32_t level_height(const struct state *fs, const struct poulsback_frame_buffer *target)
{
    return target->level_height ? target->level_height : fs->height;
}

/* A twiddled target's geometry: XSIZE, YSIZE and LINESTRIDE the level's, the clip (XMAX, YMAX)
 * the frame's (SGX535 PIXELBE1S0/S1; EMGD's transfer queue writes sub-rectangles of twiddled
 * surfaces so). Sub-tile writes use one tile and keep the target's PACKMODE. */
static void pbe_twiddled(uint8_t *pbe, const struct state *fs,
                         const struct poulsback_frame_buffer *target, uint32_t bytes, bool tail,
                         bool loaded)
{
    const uint32_t width = level_width(fs, target), height = level_height(fs, target);
    if (tail) {
        st32(pbe, (ld32(pbe) & UINT32_C(0xf0000000)) | UINT32_C(0x08008000) |
                      pbe_twiddled_linestride(width));
    } else {
        st32(pbe, (ld32(pbe) & ~UINT32_C(0x03ff0000)) | 2u << 26 | pbe_twiddled_linestride(width));
        st32(pbe + 8, ld32(pbe + 8) | (uint32_t)(__builtin_ctz(width) - 4) << 28 |
                          (uint32_t)(__builtin_ctz(height) - 4) << 24);
    }
    if (tail && loaded)
        POULSBACK_TRACE(
            "frame: loaded sub-tile %ux%u PBE %08x %08x %08x %08x span %u target BO %u\n",
            fs->width, fs->height, ld32(pbe), ld32(pbe + 4), ld32(pbe + 8), ld32(pbe + 12),
            width * height * bytes, target->handle);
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

/* S's shape for a frame of WIDTH x HEIGHT at the same origin, with that size's default viewport. */
static void region_shape(const poulsback_frame_shape *s, uint32_t width, uint32_t height,
                         poulsback_frame_shape *out)
{
    struct sgx535_window_mesh_window *v = &out->mesh.scene.foreground.window;
    *out = *s;
    out->mesh.scene.foreground.width = width;
    out->mesh.scene.foreground.height = height;
    v->viewport_scale_f32[0] = v->viewport_translate_f32[0] = uint_f32(width) - 0x00800000u;
    v->viewport_translate_f32[1] = uint_f32(height) - 0x00800000u;
    v->viewport_scale_f32[1] = v->viewport_translate_f32[1] | 0x80000000u;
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
            ret = poulsback_frame_group_get(w, fs, &shape, g->gpu_flat, true, &w->region[i]);
        }
        if (!ret && !fs->built)
            ret = state_build(w, fs, w->region[0], w->f32);
        for (uint32_t i = 0; !ret && i < w->draw_count; i++)
            if (!w->region[i]->t[w->f32].built)
                ret = template_build(w, fs, w->region[i], w->f32);
        if (ret != POULSBACK_PREPARE_NO_FIT && ret != -ENOSPC)
            break;
    }
    *out = fs;
    return ret > 0 ? -ENOSPC : ret;
}
/* The CPU draws' positions in a region frame of WIDTH x HEIGHT at the window's origin: a clip-space
 * position (W 1) moves to the region's viewport and keeps its window pixel; a window-space one
 * stays and must lie in the frame. WRITE false only checks. */
static bool region_vertices(struct poulsback_frame_writer *w, uint32_t width, uint32_t height,
                            bool write)
{
    const float sx = (float)w->fs->width / (float)width, sy = (float)w->fs->height / (float)height;
    for (uint32_t i = 0; i < w->draw_count; i++) {
        const struct draw *d = &w->draws[i];
        for (uint32_t k = 0; !d->gpu && k < d->count; k++) {
            uint8_t *v = w->vertices.map + d->offset + (size_t)k * d->g->stride;
            float p[4];
            memcpy(p, v, sizeof(p));
            if (d->g->clip ? p[3] != 1.0f : p[0] > (float)width || p[1] > (float)height)
                return false;
            if (!write || !d->g->clip)
                continue;
            p[0] = (p[0] + 1.0f) * sx - 1.0f;
            p[1] = (p[1] - 1.0f) * sy + 1.0f;
            memcpy(v, p, 8);
        }
    }
    return true;
}
/* A frame's copy of a state task at AT in the slot's PDS buffer: its PDS PROGRAM (at most
 * TASK_PDS_BYTES; DMA its relocation of the record's address) and the RECORD it DMAs TASK_PDS_BYTES
 * after it, the program's address relocated into the TA words LINK (LINK_LATE) that run it. */
static bool task_copy(struct poulsback_frame_writer *w, uint32_t at, const uint8_t *program,
                      uint32_t program_bytes, const struct late *dma, const uint8_t *record,
                      uint32_t record_bytes, uint8_t *link, const struct late *link_late)
{
    uint8_t copy[TASK_PDS_BYTES];
    const uint64_t va = w->pds.gpu_va + at;
    memcpy(copy, program, program_bytes);
    if (!relocate(copy, dma->at, &dma->r, va + TASK_PDS_BYTES, &w->pds) ||
        !relocate(link, link_late->at, &link_late->r, va, &w->pds))
        return false;
    memcpy(w->pds.map + at, copy, program_bytes);
    memcpy(w->pds.map + at + TASK_PDS_BYTES, record, record_bytes);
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
    /* The sampled object the job binds samples the window's texture, whose pitch comes from the
     * window's logical width (sgx535_background_stride_load_pitch): a region it would not sample at
     * the target's pitch ends whole, before anything changes. */
    if ((w->load_object || w->cont_object) &&
        sgx535_background_stride_load_pitch(window->width, height) != target->stride)
        return -EOPNOTSUPP;
    for (uint32_t i = 0; i < w->draw_count; i++)
        if (w->f32 && !w->draws[i].g->normalized)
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
    uint8_t vertex_pds[VERTEX_PDS_DRAW], event[EVENT_BYTES], pbe[PBE_BYTES], cpu_entry[TA_ENTRY];
    uint32_t event_at, pbe_at, ta_at, ta_bytes, n = 0, object_bo = 0, objects = 0;
    /* a target's pixel, PACKMODE (HW-TEX-004; MONO16 7, MONO8 8) and final-emit SRCSEL */
    static const uint8_t pixel[] = {4, 2, 2, 2, 1, 1, 2}, packmode[] = {0, 3, 4, 5, 8, 8, 7},
                         srcsel[] = {0, 0, 0, 0, 0, 1, 1};
    const uint32_t bytes =
        target && target->format <= POULSBACK_FRAME_TARGET_LAST ? pixel[target->format] : 4u;
    bool reset = false, mixed_pitch, mip_tail;
    int ret = 0;
    if (POULSBACK_SELFCHECK && !w->open)
        return POULSBACK_REFUSED(-EINVAL);
    w->open = false;
    if (!w->fs || !w->draw_count)
        return POULSBACK_REFUSED(-EINVAL);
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
    if (w->prepared && !fs->built)
        return -EINVAL;
    if (!fs->built && (ret = state_build(w, fs, w->draws[0].g, w->f32)))
        return ret;
    if (fs->no_depth && (region_x || region_y)) {
        term_start =
            fs->term_pds_bytes ? region_first_tile(fs->width, fs->height, region_x, region_y) : 0;
        if (!term_start)
            POULSBACK_TRACE("frame: region renders from the origin, its state's terminate is "
                            "not copied\n");
    }
    if (!chain_valid(w, target, depth) ||
        !end_fits(fs, target, depth, bytes, &mixed_pitch, &mip_tail))
        return POULSBACK_REFUSED(-EINVAL);
    for (uint32_t i = 0; i < w->draw_count; i++) {
        struct group *g = w->draws[i].g;
        if (w->f32 && !g->normalized)
            return POULSBACK_REFUSED(-EOPNOTSUPP);
        if (g->t[w->f32].built)
            continue;
        if (w->prepared)
            return -EINVAL;
        ret = template_build(w, fs, g, w->f32);
        if ((ret == -ENOSPC || ret == POULSBACK_PREPARE_NO_FIT) && !reset && !w->prepared) {
            /* Arenas full: once, wait for the GPU and rebuild from empty. */
            reset = true;
            ret = state_reset_templates(w, fs);
            i = UINT32_MAX;
        }
        if (ret)
            return ret == POULSBACK_PREPARE_NO_FIT ? -ENOSPC : ret;
    }
    for (uint32_t i = 0; i < w->draw_count; i++)
        objects += !w->draws[i].gpu;
    event_at = objects * VERTEX_PDS_DRAW;
    pbe_at = align(event_at + fs->event_bytes, 16);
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
    if (term_start && term_at + TASK_PDS_BYTES + sizeof(fs->term) > POULSBACK_FRAME_GPU_PDS) {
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
        const struct template *t = &d->g->t[w->f32];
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
        if (!relocate(vertex_pds, t->vertex_pds_late[0].at, &t->vertex_pds_late[0].r,
                      w->vertices.gpu_va + d->offset, &w->vertices))
            return POULSBACK_REFUSED(-EINVAL);
        memcpy(w->pds.map + pds_at, vertex_pds, VERTEX_PDS_DRAW);
        memcpy(cpu_entry, t->entry, TA_ENTRY);
        st32(cpu_entry + TA_COUNT, t->count_base + d->count);
        if (!relocate(cpu_entry, t->entry_late[0].at, &t->entry_late[0].r, pds_va, &w->pds))
            return POULSBACK_REFUSED(-EINVAL);
        memcpy(entry, cpu_entry, TA_STATE);
        if (d->pixel) {
            memcpy(entry + TA_STATE, d->state.word, TA_STATE);
            entry += TA_STATE;
            ta_bytes += TA_STATE;
        }
        memcpy(entry + TA_STATE, cpu_entry + TA_STATE, TA_ENTRY - TA_STATE);
    }
    {
        uint8_t trailer[TA_TRAILER], term[sizeof(fs->term)];
        memcpy(trailer, fs->ta_trailer, TA_TRAILER);
        if (term_start) {
            memcpy(term, fs->term, sizeof(term));
            st32(term + 4, ld32(term + 4) | term_start);
            if (!task_copy(w, term_at, fs->term_pds, fs->term_pds_bytes, &fs->term_record, term,
                           sizeof(term), trailer, &fs->term_trailer))
                return POULSBACK_REFUSED(-EINVAL);
        }
        memcpy(ta + ta_bytes, trailer, TA_TRAILER);
    }
    memcpy(event, fs->event, fs->event_bytes);
    /* A target whose final emit selects another part of the tile links its SRCSEL copy. */
    for (uint32_t i = 0; srcsel[target->format] && i < fs->event_uses; i++)
        if (!relocate(event, fs->event_use[i].at, &fs->event_use[i].r,
                      fs->bo[FS_USE_FRAGMENT].gpu_va + fs->srcsel_at +
                          (srcsel[target->format] - 1u) * 16u,
                      &fs->bo[FS_USE_FRAGMENT]))
            return POULSBACK_REFUSED(-EINVAL);
    for (uint32_t i = 0; i < fs->event_pbes; i++)
        if (!relocate(event, fs->event_pbe[i].at, &fs->event_pbe[i].r,
                      w->pds.gpu_va + pbe_at + fs->event_pbe[i].delta, &w->pds))
            return POULSBACK_REFUSED(-EINVAL);
    memcpy(pbe, fs->pbe, PBE_BYTES);
    {
        /* Relocate the clipped write extent, never the final row's padding. */
        struct poulsback_frame_bo t = {
            .handle = target->handle, .gpu_va = target->gpu_va, .size = target->size};
        struct sgx535_task_packet_reloc r = fs->pbe_target;
        if (target->twiddled)
            r.span_bytes = level_width(fs, target) * level_height(fs, target) * bytes;
        else
            r.span_bytes = (fs->height - 1u) * target->stride + fs->width * bytes;
        if (!relocate(pbe, fs->pbe_target_at, &r, target->gpu_va, &t))
            return POULSBACK_REFUSED(-EINVAL);
    }
    /* The second emit's source 0 PACKMODE (31:28) and LINESTRIDE (25:16) in pairs of pixels, in the
     * job's copy of the PBE words. A twiddled target's stride is set by its width below. */
    if (target->format || (mixed_pitch && !target->twiddled))
        st32(pbe, (ld32(pbe) & ~UINT32_C(0xf3ff0000)) | (uint32_t)packmode[target->format] << 28 |
                      (target->twiddled ? 0 : (target->stride / bytes - 1u) / 2u << 16));
    if (target->twiddled)
        pbe_twiddled(pbe, fs, target, bytes, mip_tail, w->load);
    memcpy(w->pds.map + event_at, event, fs->event_bytes);
    memcpy(w->pds.map + pbe_at, pbe, PBE_BYTES);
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
    memcpy(job->ta, fs->ta, sizeof(job->ta));
    memcpy(job->raster, fs->raster, sizeof(job->raster));
    job->ta_count = fs->ta_count;
    job->raster_count = fs->raster_count;
    job->ta[fs->ta_stream_reg].bo = 1u + JOB_SLOT_PDS;
    job->ta[fs->ta_stream_reg].bo_offset = ta_at;
    job->raster[fs->event_reg].bo = 1u + JOB_SLOT_PDS;
    job->raster[fs->event_reg].bo_offset = event_at;
    /* A frame without depth loads its colour only (ZLS load bits only with a depth/stencil buffer,
     * as EMGD's GL does). A job stores nothing when its planes are discarded, absent, or loaded
     * from the buffer it stores them to and unwritten
     * (docs/internals/mesa/frames.md#unchanged-depth), and only with NOSTORE_SPLIT: a kernel
     * without it would HOLD such a job's second out of memory. */
    const bool zs_unchanged = load_depth && !chain && !w->use.zs_written;
    const bool zs_skip =
        depth->nostore_split && (depth->no_depth_store || zs_unchanged || fs->no_depth);
    for (uint32_t i = 0; i < fs->raster_count; i++) {
        if (fs->depth_regs & (1u << i))
            job->raster[i].bo = n - 1u; /* depth: the second to last */
        if (job->raster[i].offset == ZLSCTL) {
            if ((load_depth || mixed_pitch) &&
                (ret = zls_bind(&job->raster[i], mixed_pitch ? depth->stride / 4u : 0, load_depth)))
                return ret;
            if (term_start)
                job->raster[i].value &= ~SGX535_ZLS_FORCE_STORE;
            /* No store bit, FORCEZSTORE among them. No forced load meets an empty tile with
             * PROCESSEMPTY clear: a loading job keeps its mask entry. */
            if (zs_skip)
                job->raster[i].value &= ~SGX535_ZLS_STORE;
            if (depth->tiled)
                job->raster[i].value |= SGX535_ZLS_TILED;
        }
    }
    chain_job(job, fs, depth);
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

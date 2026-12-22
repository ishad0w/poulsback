// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx535_spm.h"
#include "sgx535_zls.h"

/* Event status and ack (0x12c, 0x134) bits the programs poll. */
#define OTPM_INVALIDATED UINT32_C(0x00100000)
#define STATE_STORED 0x10u
#define STATE_LOADED 0x20u
#define STATE_CLEARED 0x40u
#define OTPM_FLUSHED UINT32_C(0x00080000)
#define CONTROL_CLEARED 0x200u
#define ZLS_FORMAT UINT32_C(0x00030000)
#define ZLS_FORMAT_DPM ZLS_FORMAT /* ZLOADFORMAT 3: the DPM's own buffer */
#define ADDRESS_LIMIT UINT32_C(0x10000000)

static void add(struct sgx535_spm_program *p, uint32_t kind, uint32_t offset, uint32_t value)
{
    p->actions[p->count++] = (struct sgx535_engine121_action){kind, offset, value, 0};
}

static void wait_ack(struct sgx535_spm_program *p, uint32_t bits)
{
    p->actions[p->count++] =
        (struct sgx535_engine121_action){SGX535_ENGINE121_WAIT_SET, 0x12c, bits, bits};
    add(p, SGX535_ENGINE121_WRITE, 0x134, bits);
    p->actions[p->count++] =
        (struct sgx535_engine121_action){SGX535_ENGINE121_WAIT_CLEAR, 0x12c, 0, bits};
}

enum sgx535_engine121_status sgx535_spm_te_step_build(uint32_t zls, uint32_t ceiling,
                                                      struct sgx535_spm_program *out)
{
    if (!out)
        return SGX535_ENGINE121_INVALID;
    if (ceiling > 0xffffu || zls >= ceiling)
        return SGX535_ENGINE121_RANGE;
    out->count = 0;
    add(out, SGX535_SPM_PAUSE, 0xa74, 1);
    add(out, SGX535_ENGINE121_WRITE, 0x24c, 1);
    wait_ack(out, OTPM_INVALIDATED);
    add(out, SGX535_ENGINE121_WRITE, 0x624, zls + 1u);
    add(out, SGX535_SPM_SET_BITS, 0x218, UINT32_C(0x00400000)); /* complete on terminate */
    add(out, SGX535_SPM_RELOAD, 0x684, 1);
    add(out, SGX535_ENGINE121_WRITE, 0x69c, 1);
    return SGX535_ENGINE121_OK;
}

enum sgx535_engine121_status sgx535_spm_abort_build(struct sgx535_spm_program *out)
{
    if (!out)
        return SGX535_ENGINE121_INVALID;
    out->count = 0;
    add(out, SGX535_ENGINE121_WRITE, 0x24c, 1);
    wait_ack(out, OTPM_INVALIDATED);
    add(out, SGX535_ENGINE121_WRITE, 0x69c, 4); /* ABORTALL */
    add(out, SGX535_SPM_SET_BITS, 0xa74, 1);
    return SGX535_ENGINE121_OK;
}

enum sgx535_engine121_status sgx535_spm_handoff_build(uint32_t dpm_id, uint32_t context,
                                                      uint32_t state_table, int partial,
                                                      struct sgx535_spm_program *out)
{
    uint32_t id;
    if (!out || context > 1 || !state_table)
        return SGX535_ENGINE121_INVALID;
    if (state_table & 15u)
        return SGX535_ENGINE121_ALIGNMENT;
    if ((dpm_id >> 2 & 1u) != context || (dpm_id & 1u) != context)
        return SGX535_ENGINE121_STALE;
    id = SGX535_SPM_HANDOFF_DPM_ID(dpm_id, context);
    out->count = 0;
    if (partial)
        add(out, SGX535_ENGINE121_WRITE, 0x658, 1);
    add(out, SGX535_ENGINE121_WRITE, 0x630, id);
    add(out, SGX535_ENGINE121_WRITE, 0x62c, state_table);
    add(out, SGX535_SPM_CLEAR_BITS, 0xc74, 0x200); /* store and load through the TA requester */
    if (partial < 0)
        return SGX535_ENGINE121_OK;
    add(out, SGX535_ENGINE121_WRITE, 0x694, 1);
    wait_ack(out, STATE_STORED);
    add(out, SGX535_ENGINE121_WRITE, 0x694, 2);
    wait_ack(out, STATE_CLEARED);
    add(out, SGX535_ENGINE121_WRITE, 0x630, id ^ 1u); /* LS on !c */
    add(out, SGX535_ENGINE121_WRITE, 0x694, 4);
    wait_ack(out, STATE_LOADED);
    add(out, SGX535_ENGINE121_WRITE, 0x630, id);
    add(out, SGX535_ENGINE121_WRITE, 0x65c, 0);
    return SGX535_ENGINE121_OK;
}

enum sgx535_engine121_status sgx535_spm_handoff_head_build(uint32_t dpm_id, uint32_t context,
                                                           uint32_t state_table,
                                                           struct sgx535_spm_program *out)
{
    return sgx535_spm_handoff_build(dpm_id, context, state_table, -1, out);
}

enum sgx535_engine121_status sgx535_spm_state_build(uint32_t op, struct sgx535_spm_program *out)
{
    uint32_t bit;
    if (!out)
        return SGX535_ENGINE121_INVALID;
    if (op == SGX535_SPM_STATE_STORE)
        bit = STATE_STORED;
    else if (op == SGX535_SPM_STATE_CLEAR)
        bit = STATE_CLEARED;
    else if (op == SGX535_SPM_STATE_LOAD)
        bit = STATE_LOADED;
    else
        return SGX535_ENGINE121_INVALID;
    out->count = 0;
    add(out, SGX535_ENGINE121_WRITE, 0x694, op);
    wait_ack(out, bit);
    return SGX535_ENGINE121_OK;
}

uint32_t sgx535_spm_mte_rgn(const uint32_t *table, uint32_t page)
{
    uint32_t i;
    if (!table)
        return SGX535_SPM_NO_PAGE;
    for (i = 0; i < SGX535_SPM_RGNS; i++)
        if ((table[2 * i] >> 16) && (table[2 * i + 1] & 0xffffu) == page)
            return i;
    return SGX535_SPM_NO_PAGE;
}

int sgx535_spm_mte_reachable(const uint32_t rgn[2], uint32_t page, uint32_t pages,
                             uint32_t (*read)(void *ctx, uint32_t page), void *ctx)
{
    uint32_t count, at, prev = SGX535_SPM_NO_PAGE, i;
    if (!rgn || !read || page >= pages || pages > SGX535_SPM_NO_PAGE)
        return 0;
    count = rgn[0] >> 16;
    at = rgn[0] & 0xffffu;
    for (i = 0; i < count && at < pages; i++) {
        uint32_t word = read(ctx, at);
        if (word >> 16 != prev)
            return 0;
        if (at == page)
            return 1;
        prev = at;
        at = word & 0xffffu;
    }
    return 0;
}

void sgx535_spm_mte_unlink(struct sgx535_spm_mte_unlink *u)
{
    uint32_t prev = u->word >> 16, next = u->word & 0xffffu, count;
    u->word = UINT32_C(0xffffffff);
    if (prev != SGX535_SPM_NO_PAGE)
        u->prev_word = (u->prev_word & UINT32_C(0xffff0000)) | next;
    else
        u->rgn[0] = (u->rgn[0] & UINT32_C(0xffff0000)) | next;
    count = ((u->rgn[0] >> 16) - 1u) & 0xffffu;
    u->rgn[0] = (u->rgn[0] & 0xffffu) | count << 16;
    if (next != SGX535_SPM_NO_PAGE)
        u->next_word = (u->next_word & 0xffffu) | prev << 16;
    else
        u->rgn[1] = (u->rgn[1] & UINT32_C(0xffff0000)) | prev;
}

static int dummy_valid(const struct sgx535_spm_dummy *d)
{
    uint32_t load = d->load - d->base, store = d->store - d->base;
    if ((d->base & 0xfffffu) || d->load < d->base || d->store < d->base || ((load | store) & 15u))
        return 0;
    if (load > ADDRESS_LIMIT - SGX535_SPM_DUMMY_BYTES ||
        store > ADDRESS_LIMIT - SGX535_SPM_DUMMY_BYTES)
        return 0;
    return load >= store + SGX535_SPM_DUMMY_BYTES || store >= load + SGX535_SPM_DUMMY_BYTES;
}

static int kept(uint32_t kind, const struct sgx535_engine121_action *a)
{
    return kind == SGX535_SPM_RENDER_FINAL || a->kind != SGX535_ENGINE121_WRITE ||
           (a->offset != 0x658 && a->offset != 0x65c);
}

/* A render after the job's first (a later partial render, the final) reloads what an earlier render
 * of the scene stored: the load bases name the store bases (0x484 the depth's 0x488, 0x48c the
 * stencil's 0x490) and the load format is the store format. So a split chain's first job, which
 * loads the previous depth and stores a scratch, reloads the scratch. A base the job does not write
 * stays. */
static void reload_from_store(struct sgx535_engine121_action *a, size_t n)
{
    uint32_t depth = 0, stencil = 0;
    int have_depth = 0, have_stencil = 0;
    size_t i;
    for (i = 0; i < n; i++) {
        if (a[i].offset == 0x488) {
            depth = a[i].value;
            have_depth = 1;
        } else if (a[i].offset == 0x490) {
            stencil = a[i].value;
            have_stencil = 1;
        }
    }
    for (i = 0; i < n; i++) {
        if (a[i].offset == 0x484 && have_depth)
            a[i].value = depth;
        else if (a[i].offset == 0x48c && have_stencil)
            a[i].value = stencil;
        else if (a[i].offset == 0x480)
            a[i].value = sgx535_zls_reload_format(a[i].value);
    }
}

/* A render through the draw-mask scratch: a partial render stores to it (0x488, 0x490) and a render
 * after the first loads from it (0x484, 0x48c), F32Z on that side, the stencil plane apart (its
 * base with ENABLE). A side without a stencil plane loads or stores no stencil: F32Z would read or
 * write it at the job's own stencil base. The other side stays the job's. */
static void through_mask(struct sgx535_engine121_action *a, size_t n,
                         const struct sgx535_spm_render *r)
{
    const int load = r->done != 0, store = r->kind == SGX535_SPM_RENDER_PARTIAL;
    const int stencil = (r->planes & SGX535_SPM_STENCIL) != 0;
    size_t i;
    for (i = 0; i < n; i++) {
        uint32_t v = a[i].value;
        if ((a[i].offset == 0x484 && load) || (a[i].offset == 0x488 && store)) {
            a[i].value = r->mask.depth;
        } else if (stencil && ((a[i].offset == 0x48c && load) || (a[i].offset == 0x490 && store))) {
            a[i].value = r->mask.stencil | SGX535_SPM_DUMMY_ENABLE;
        } else if (a[i].offset == 0x480) {
            if (!stencil)
                v &= ~((load ? SGX535_ZLS_STENCIL_LOAD : 0u) |
                       (store ? SGX535_ZLS_STENCIL_STORE : 0u));
            a[i].value = (v & ~SGX535_ZLS_FORMATS) |
                         sgx535_zls_formats(load ? SGX535_ZLS_F32Z : v >> 16 & 3u,
                                            store ? SGX535_ZLS_F32Z : v >> 18 & 3u);
        }
    }
}

enum sgx535_engine121_status sgx535_spm_render_build(const struct sgx535_spm_render *r,
                                                     struct sgx535_spm_program *out)
{
    struct sgx535_engine121_action tail[SGX535_ENGINE121_RASTER_ACTIONS];
    enum sgx535_engine121_status status;
    size_t tail_count, i;
    uint32_t bits = 0, dropped = 0;
    int final;
    if (!out || !r || (r->client_count && !r->client) || r->planes > 3u)
        return SGX535_ENGINE121_INVALID;
    if (r->kind < SGX535_SPM_RENDER_PARTIAL || r->kind > SGX535_SPM_RENDER_FINAL)
        return SGX535_ENGINE121_INVALID;
    final = r->kind == SGX535_SPM_RENDER_FINAL;
    if (final && !r->done)
        return SGX535_ENGINE121_INVALID;
    /* At most six writes of ours between the job's writes and the tail. */
    if (r->client_count > SGX535_SPM_ACTIONS - 6u - SGX535_ENGINE121_RASTER_ACTIONS)
        return SGX535_ENGINE121_NO_SPACE;
    for (i = 0; i < r->client_count; i++) {
        if (r->client[i].kind != SGX535_ENGINE121_WRITE)
            return SGX535_ENGINE121_INVALID;
        if (r->client[i].offset == 0x480 && (r->client[i].value & ZLS_FORMAT) == ZLS_FORMAT_DPM)
            return SGX535_ENGINE121_UNSUPPORTED;
        /* the reload would turn a store format 3 into a load format 3 */
        if (r->client[i].offset == 0x480 && r->planes && r->done &&
            (r->client[i].value >> 2 & ZLS_FORMAT) == ZLS_FORMAT_DPM)
            return SGX535_ENGINE121_UNSUPPORTED;
    }
    if (!r->planes && !dummy_valid(&r->dummy))
        return SGX535_ENGINE121_RANGE;
    if ((r->mask.depth | r->mask.stencil) & (~(ADDRESS_LIMIT - 1u) | 15u))
        return SGX535_ENGINE121_RANGE;
    if (r->mask.on > 1u || (!r->mask.on && (r->mask.depth | r->mask.stencil)))
        return SGX535_ENGINE121_INVALID;
    status =
        sgx535_engine121_raster_build(r->scene, tail, SGX535_ENGINE121_RASTER_ACTIONS, &tail_count);
    if (status != SGX535_ENGINE121_OK)
        return status;
    /* A partial or whole-scene render keeps PARTIAL_RENDER and the LSS context as the handoff left
     * them: the tail's one write of each goes. */
    for (i = 0; i < tail_count; i++)
        dropped += kept(r->kind, &tail[i]) ? 0u : 1u;
    if (!final && dropped != 2)
        return SGX535_ENGINE121_FAULT;

    out->count = 0;
    for (i = 0; i < r->client_count; i++)
        out->actions[out->count++] = r->client[i];
    if (r->planes && r->mask.on)
        through_mask(out->actions, r->client_count, r);
    else if (r->planes && r->done)
        reload_from_store(out->actions, r->client_count);
    if (!r->planes) {
        add(out, SGX535_ENGINE121_WRITE, 0xcb0, r->dummy.base);
        add(out, SGX535_ENGINE121_WRITE, 0x48c,
            (r->dummy.load - r->dummy.base) | SGX535_SPM_DUMMY_ENABLE);
        add(out, SGX535_ENGINE121_WRITE, 0x490,
            (r->dummy.store - r->dummy.base) | SGX535_SPM_DUMMY_ENABLE);
        add(out, SGX535_ENGINE121_WRITE, 0x480, SGX535_ZLS_STENCIL_STORE | SGX535_ZLS_STENCIL_LOAD);
    } else {
        /* Render number done of a chain: one more follows it unless it is the final raster. */
        bits = sgx535_zls_render_bits(r->planes, r->done, r->done + (final ? 1u : 2u), 0);
        add(out, SGX535_SPM_SET_BITS, 0x480, bits);
    }
    add(out, SGX535_SPM_SET_BITS, 0x414, 0x100); /* PROCESSEMPTY */
    if (r->continuation && r->done)
        add(out, SGX535_ENGINE121_WRITE, 0x4c4, r->continuation);
    for (i = 0; i < tail_count; i++)
        if (kept(r->kind, &tail[i]))
            out->actions[out->count++] = tail[i];
    return SGX535_ENGINE121_OK;
}

enum sgx535_engine121_status sgx535_spm_end_build(uint32_t kind, uint32_t steps, uint32_t zls_base,
                                                  uint32_t te_psg, struct sgx535_spm_program *out)
{
    if (!out || (kind != SGX535_SPM_END_RESTART && kind != SGX535_SPM_END_WHOLE))
        return SGX535_ENGINE121_INVALID;
    if (kind == SGX535_SPM_END_WHOLE && steps)
        return SGX535_ENGINE121_INVALID;
    if (steps && zls_base > 0xffffu)
        return SGX535_ENGINE121_RANGE;
    out->count = 0;
    if (steps) {
        add(out, SGX535_ENGINE121_WRITE, 0x624, zls_base);
        add(out, SGX535_SPM_RELOAD, 0x684, 1);
        add(out, SGX535_ENGINE121_WRITE, 0x218, te_psg);
    }
    add(out, SGX535_SPM_CLEAR_BITS, 0xa74, 1);
    add(out, SGX535_ENGINE121_WRITE, 0x698, 2); /* CONTROL CLEAR */
    add(out, SGX535_ENGINE121_WRITE, 0x658, 0);
    wait_ack(out, CONTROL_CLEARED);
    add(out, SGX535_ENGINE121_WRITE, 0x65c, 0);
    if (kind == SGX535_SPM_END_RESTART) {
        add(out, SGX535_ENGINE121_WRITE, 0x69c, 1);
        return SGX535_ENGINE121_OK;
    }
    add(out, SGX535_ENGINE121_WRITE, 0x694, 2);
    add(out, SGX535_ENGINE121_WRITE, 0x698, 2);
    add(out, SGX535_ENGINE121_WRITE, 0x24c, 1);
    wait_ack(out, STATE_CLEARED | CONTROL_CLEARED | OTPM_INVALIDATED);
    return SGX535_ENGINE121_OK;
}

enum sgx535_engine121_status sgx535_spm_ta_end_build(uint32_t steps, uint32_t zls_base,
                                                     struct sgx535_spm_program *out)
{
    if (!out || !steps)
        return SGX535_ENGINE121_INVALID;
    if (zls_base > 0xffffu)
        return SGX535_ENGINE121_RANGE;
    out->count = 0;
    add(out, SGX535_ENGINE121_WRITE, 0x624, zls_base);
    add(out, SGX535_SPM_RELOAD, 0x684, 1);
    add(out, SGX535_SPM_CLEAR_BITS, 0xa74, 0xf); /* every data master on */
    return SGX535_ENGINE121_OK;
}

enum sgx535_engine121_status sgx535_spm_csm_flush_build(uint32_t base,
                                                        struct sgx535_spm_program *out)
{
    if (!out || (base & 15u)) /* ADDR holds bits 31:4 */
        return SGX535_ENGINE121_INVALID;
    out->count = 0;
    add(out, SGX535_ENGINE121_WRITE, 0x230, base);
    add(out, SGX535_ENGINE121_WRITE, 0x24c, 4); /* CSM_FLUSH */
    wait_ack(out, OTPM_FLUSHED);
    return SGX535_ENGINE121_OK;
}

uint32_t sgx535_spm_csm_find(const uint32_t *csm, uint32_t *page)
{
    uint32_t i;
    for (i = 0; csm && page && i < SGX535_SPM_RGNS; i++)
        if (csm[i] & UINT32_C(0x04000000)) {
            *page = (csm[i] & UINT32_C(0x03fffc00)) >> 10;
            return i;
        }
    return SGX535_SPM_NO_PAGE;
}

void sgx535_spm_reissue(struct sgx535_spm_reissue *r)
{
    uint32_t prev = r->word >> 16, next = r->word & 0xffffu, count = r->rgn[0] >> 16;
    /* out of the free list */
    if (prev != SGX535_SPM_NO_PAGE)
        r->prev_word = (r->prev_word & UINT32_C(0xffff0000)) | next;
    else
        r->head = next;
    if (next != SGX535_SPM_NO_PAGE) {
        r->next_word = (r->next_word & 0xffffu) | prev << 16;
        if (r->previous == r->page)
            r->previous = prev;
    } else {
        r->tail = prev;
        r->previous = r->prev_word >> 16;
    }
    /* onto the region's end, its count + 1 */
    if (count) {
        r->tail_word = (r->tail_word & UINT32_C(0xffff0000)) | r->page;
        r->word = (r->rgn[1] & 0xffffu) << 16 | SGX535_SPM_NO_PAGE;
    } else {
        r->rgn[0] = (r->rgn[0] & UINT32_C(0xffff0000)) | r->page;
        r->word = UINT32_C(0xffffffff);
    }
    r->rgn[0] = (r->rgn[0] & 0xffffu) | ((count + 1u) & 0xffffu) << 16;
    r->rgn[1] = (r->rgn[1] & UINT32_C(0xffff0000)) | r->page;
}

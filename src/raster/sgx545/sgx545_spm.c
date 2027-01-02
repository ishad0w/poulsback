// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx545_spm.h"
#include "sgx_engine_internal.h"
#include "sgx_spm_internal.h"
#include "sgx545_engine.h"

/* The depth word (0x480). FORCE: every tile of the depth plane, drawn or not, with the draw mask. */
#define LOAD_ALL 0x00000002u
#define STORE_ALL 0x00000004u
#define LOAD_TILED 0x00001000u
#define STORE_TILED 0x00010000u
#define STENCIL_LOAD 0x00002000u
#define DEPTH_LOAD 0x00004000u
#define DEPTH_LOAD_FORCE 0x00008000u
#define STENCIL_STORE 0x00020000u
#define DEPTH_STORE 0x00040000u
#define DEPTH_STORE_FORCE 0x00080000u
#define FORMATS 0x00e00000u

#define EMPTY_TILES 0x100u /* 0x414 */
#define VERTICES_OFF 1u    /* 0xa74 */

static void put(struct sgx_spm_program *p, uint32_t offset, uint32_t value)
{
    spm_add(p, SGX_ENGINE_WRITE, offset, value);
}

static void wait_event(struct sgx_spm_program *p, uint32_t events)
{
    size_t n = p->count;

    event_barrier(p->actions, &n, 0x12c, 0x134, events);
    p->count = (uint32_t)n;
}

/* ZLS is compared with all pages in use, GLOBAL with those of the global list. */
static void limits(struct sgx_spm_program *p, uint32_t zls, uint32_t global)
{
    put(p, 0x624, zls);
    put(p, 0x628, global | 0x10000u);
    spm_add(p, SGX_SPM_RELOAD, 0x684, 1);
    spm_add(p, SGX_SPM_CLEAR_BITS, 0xa74, VERTICES_OFF);
}

enum sgx_engine_status sgx545_spm_raise_build(uint32_t base, struct sgx_spm_program *out)
{
    if (!out)
        return SGX_ENGINE_INVALID;
    if (base > 0xffffu - 2u)
        return SGX_ENGINE_RANGE;
    out->count = 0;
    spm_add(out, SGX_SPM_PAUSE, 0xa74, VERTICES_OFF);
    spm_add(out, SGX_SPM_SET_BITS, 0x218, 0x00500000u);
    limits(out, base + 2u, base + 1u);
    return SGX_ENGINE_OK;
}

enum sgx_engine_status sgx545_spm_handoff_build(uint32_t dpm_id, uint32_t context,
                                                uint32_t state_table, int partial,
                                                struct sgx_spm_program *out)
{
    static const uint16_t state[2] = {0x62c, 0x674};
    enum sgx_engine_status status;
    uint32_t id;

    if (!out)
        return SGX_ENGINE_INVALID;
    status = spm_handoff_id(dpm_id, context, state_table, &id);
    if (status != SGX_ENGINE_OK)
        return status;
    out->count = 0;
    put(out, 0x630, id);
    put(out, state[context], state_table);
    spm_add(out, SGX_SPM_CLEAR_BITS, 0xc74, 0x200); /* the state by the TA's page directory */
    put(out, 0x694, SGX_SPM_STATE_STORE);
    wait_event(out, 0x10);
    put(out, 0x694, SGX_SPM_STATE_CLEAR);
    wait_event(out, 0x40);
    put(out, 0x630, id ^ 1u); /* the state operations on the other context */
    put(out, state[!context], state_table);
    put(out, 0x694, SGX_SPM_STATE_LOAD);
    wait_event(out, 0x20);
    put(out, 0x630, id);
    put(out, 0x65c, 0);
    if (partial)
        put(out, 0x658, 1);
    return SGX_ENGINE_OK;
}

/* The depth word of render R: a render after the first loads what the one before it stored, and one
 * that is not the last stores. */
static uint32_t depth_word(uint32_t word, const struct sgx_spm_render *r)
{
    const int more = r->kind == SGX_SPM_RENDER_PARTIAL;

    if (r->done) {
        word &= ~LOAD_TILED;
        if (word & STORE_TILED)
            word |= LOAD_TILED;
    }
    if (r->planes && r->done)
        word |= LOAD_ALL;
    if (r->planes && more)
        word |= STORE_ALL;
    if (r->planes & SGX_SPM_DEPTH)
        word |= (r->done || more ? DEPTH_LOAD : 0) | (r->done ? DEPTH_LOAD_FORCE : 0) |
                (more ? DEPTH_STORE | DEPTH_STORE_FORCE : 0);
    if (r->planes & SGX_SPM_STENCIL)
        word |= (r->done || more ? STENCIL_LOAD : 0) | (more ? STENCIL_STORE : 0);
    return word;
}

enum sgx_engine_status sgx545_spm_render_build(const struct sgx_spm_render *r,
                                               struct sgx_spm_program *out)
{
    struct sgx_engine_raster tail = {0};
    uint32_t i, depth = 0, stencil = 0;
    enum sgx_engine_status status;
    size_t n;

    if (!out || !r || (r->client_count && !r->client) ||
        r->planes > (SGX_SPM_DEPTH | SGX_SPM_STENCIL) || r->kind < SGX_SPM_RENDER_PARTIAL ||
        r->kind > SGX_SPM_RENDER_FINAL || (r->kind == SGX_SPM_RENDER_FINAL && !r->done))
        return SGX_ENGINE_INVALID;
    if (r->mask.on)
        return SGX_ENGINE_UNSUPPORTED;
    /* the background is one write of ours beside the tail */
    if (r->client_count > SGX_SPM_ACTIONS - 1u - SGX545_ENGINE_RASTER_ACTIONS)
        return SGX_ENGINE_NO_SPACE;
    for (i = 0; i < r->client_count; i++) {
        const struct sgx_engine_action *const a = &r->client[i];

        if (a->kind != SGX_ENGINE_WRITE)
            return SGX_ENGINE_INVALID;
        switch (a->offset) {
        case 0x480:
            if (a->value & FORMATS)
                return SGX_ENGINE_UNSUPPORTED;
            break;
        case 0x488:
            depth = a->value;
            break;
        case 0x490:
            stencil = a->value;
            break;
        default:
            break;
        }
    }
    status = sgx_engine_regions(sgx545_engine_scene_build, r->scene, &tail);
    if (status != SGX_ENGINE_OK)
        return status;
    tail.in_split = r->kind != SGX_SPM_RENDER_FINAL;
    if (tail.in_split) /* the TA goes on in the same array */
        tail.next_regions = tail.regions;

    out->count = 0;
    for (i = 0; i < r->client_count; i++) {
        struct sgx_engine_action a = r->client[i];

        if (a.offset == 0x480)
            a.value = depth_word(a.value, r);
        else if (a.offset == 0x484 && r->done && (r->planes & SGX_SPM_DEPTH))
            a.value = depth;
        else if (a.offset == 0x48c && r->done && (r->planes & SGX_SPM_STENCIL))
            a.value = stencil;
        else if (a.offset == 0x414 && r->kind == SGX_SPM_RENDER_PARTIAL)
            a.value |= EMPTY_TILES;
        out->actions[out->count++] = a;
    }
    if (r->continuation && r->done)
        put(out, 0x4c4, r->continuation);
    n = sgx545_engine_raster_build(&tail, out->actions + out->count);
    out->count += (uint32_t)n;
    return SGX_ENGINE_OK;
}

enum sgx_engine_status sgx545_spm_lower_build(uint32_t base, struct sgx_spm_program *out)
{
    if (!out)
        return SGX_ENGINE_INVALID;
    if (base > 0xffffu)
        return SGX_ENGINE_RANGE;
    out->count = 0;
    spm_add(out, SGX_SPM_PAUSE, 0xa74, VERTICES_OFF);
    limits(out, base, base);
    return SGX_ENGINE_OK;
}

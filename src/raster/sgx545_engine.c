// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "sgx545_engine.h"
#include "sgx535_engine121_internal.h"

#define TILE_WIDTH 32u
#define TILE_HEIGHT 16u
#define PAGE 4096u
/* Three places that the TA keeps its state in, one page each, in front of the region arrays. They
 * hold zeros when the storage is new, and only the core writes them. */
#define STATE_BYTES (3u * PAGE)
/* struct sgx535_engine121_scene: words 7 and 9 as there */
#define WORD_TAILS 8
static const struct {
    uint16_t reg;
    uint16_t word;
} scene_registers[] = {{0x208, 2}, {0x20c, 3}, {0x210, 5},
                       {0x214, 4}, {0x248, 6}, {0x2a8, WORD_TAILS}};

enum { W = SGX535_ENGINE121_WRITE };
const struct sgx535_engine121_action sgx545_engine_start_up[] = {
    /* which sources the second group of events has */
    {W, 0x818, 0x7ff, 0},
    {W, 0x810, 1, 0},
    {W, 0x814, 0xffff, 0},
    {W, 0x110, 0, 0},
    {W, 0x130, 0, 0},
    {W, 0x13c, 0, 0},
    {W, 0xa58, 0, 0},
    {W, 0xa7c, 0, 0},
    {W, 0xa80, 0, 0},
    /* Tasks and partitions: ten for vertices (31:27), 31 for pixels (26:22); what the
     * fields below count is not known. */
    {W, 0xa74, 0x57e08200u, 0},
    {W, 0x4e8, 0x100, 0},
    {W, 0xa78, 0x2c, 0},
    {W, 0xaac, 0x45, 0},
    {W, 0xabc, 0x0e, 0},
    {W, 0x800, 0x30, 0},
    {W, 0x804, 0xffff, 0},
    {W, 0xa00, 0x7c000, 0},
    {W, 0xb30, 0x100, 0},
    {W, 0x630, 0, 0},
    /* one sample, at the pixel's centre */
    {W, 0x204, 0x20000000u, 0},
    {W, 0x230, 0x88, 0},
    {W, 0x418, 1, 0},
    {W, 0x4c8, 0x88, 0},
    {W, 0x520, 0, 0},
    {W, 0x42c, 0x80000000u, 0},
    /* one layer; the parts of the TA that no client uses */
    {W, 0x74c, 0, 0},
    {W, 0x73c, 0, 0},
    {W, 0xaa0, 0xffffffffu, 0},
    {W, 0xa04, 0, 0},
    {W, 0x2b0, 0, 0},
    {W, 0x2b4, 0, 0},
    {W, 0x2d0, 0, 0},
    {W, 0x2d4, 0, 0},
    {W, 0x324, 0, 0},
    {W, 0x364, 0, 0},
    {W, 0x368, 0, 0},
    {W, 0x370, 0, 0},
    {W, 0x374, 0, 0},
    {W, 0x148, 0, 0},
    {W, 0x494, 0xff, 0}};

/* The macrotiles on an axis of TILES tiles, and how many tiles each has there. */
static uint32_t macrotile_step(uint32_t tiles, uint32_t macrotiles)
{
    return ((tiles + macrotiles - 1u) / macrotiles + 3u) & ~3u;
}

/* The field of one axis: where the second, the third and the fourth macrotile start. Of two all
 * three name the second. */
static uint32_t macrotile_word(uint32_t step, uint32_t macrotiles)
{
    return macrotiles == 2u ? step << 22 | step << 12 | step
                            : step << 22 | 2u * step << 12 | 3u * step;
}

enum sgx535_engine121_status sgx545_engine_scene_build(uint32_t width, uint32_t height,
                                                       struct sgx535_engine121_scene *out)
{
    struct sgx535_engine121_scene s = {0};
    uint32_t tiles_x, tiles_y, step_x, step_y, macrotiles, span, side = 1;

    if (!out || !width || !height)
        return SGX535_ENGINE121_INVALID;
    if (width > 2048u || height > 2048u)
        return SGX535_ENGINE121_UNSUPPORTED;
    tiles_x = (width + TILE_WIDTH - 1u) / TILE_WIDTH;
    tiles_y = (height + TILE_HEIGHT - 1u) / TILE_HEIGHT;
    macrotiles = width * height < 640u * 480u ? 2u : 4u;
    step_x = macrotile_step(tiles_x, macrotiles);
    step_y = macrotile_step(tiles_y, macrotiles);
    s.width = width;
    s.height = height;
    s.words[2] = macrotile_word(step_x, macrotiles) | (macrotiles == 4u ? 0x80000000u : 0);
    s.words[3] = macrotile_word(step_y, macrotiles);
    s.words[4] = step_x * step_y;
    s.words[5] = (tiles_y - 1u) << 12 | (tiles_x - 1u);
    s.words[6] = (height - 1u) << 16 | (width - 1u);
    /* A tail pointer for each tile of a square around all macrotiles. The core clears them. */
    span = macrotiles * (step_x > step_y ? step_x : step_y);
    while (side < span)
        side *= 2u;
    s.words[WORD_TAILS] = 4u * side * side;
    s.words[7] = ((s.words[WORD_TAILS] + PAGE - 1u) & ~(PAGE - 1u)) + STATE_BYTES;
    s.words[9] = s.words[7] + 12u * macrotiles * macrotiles * s.words[4];
    s.allocation_bytes = s.words[9];
    *out = s;
    return SGX535_ENGINE121_OK;
}

static void wait_event(struct sgx535_engine121_action *a, size_t *n, uint32_t events)
{
    event_barrier(a, n, 0x12c, 0x134, events);
}

/* The code, then the PDS data for PDS_INV's side and the PDS code: one wait for both. */
static void cache_kicks(struct sgx535_engine121_action *a, size_t *n, uint32_t pds_inv,
                        uint32_t status)
{
    write_action(a, n, 0x804, 0x1000ffffu);
    wait_event(a, n, 0x04000000u);
    write_action(a, n, pds_inv, 1);
    write_action(a, n, 0xae0, 1);
    event_barrier(a, n, 0x138, 0x140, status);
}

enum sgx535_engine121_status
sgx545_engine_ta_build(const struct sgx535_engine121_scene_binding *binding,
                       struct sgx535_engine121_action *out, size_t capacity, size_t *written)
{
    struct sgx535_engine121_scene scene, layout;
    enum sgx535_engine121_status r;
    uint32_t base, state;
    size_t n = 0, i;

    if (!out || !written || capacity < SGX545_ENGINE_TA_ACTIONS)
        return out && written ? SGX535_ENGINE121_NO_SPACE : SGX535_ENGINE121_INVALID;
    r = sgx535_engine121_bound_scene(sgx545_engine_scene_build, binding, &scene, &layout);
    if (r != SGX535_ENGINE121_OK)
        return r;
    base = (uint32_t)binding->gpu_va_bytes;
    state = base + layout.words[7] - STATE_BYTES;
    for (i = 0; i < sizeof(scene_registers) / sizeof(scene_registers[0]); i++)
        write_action(out, &n, scene_registers[i].reg, scene.words[scene_registers[i].word]);
    write_action(out, &n, 0x21c,
                 base + sgx535_engine121_region_offset(&layout, binding->region_array));
    write_action(out, &n, 0x220, base);
    write_action(out, &n, 0xc90, 0x30000000u);
    cache_kicks(out, &n, 0xad0, 0x27);
    /* The state and the control part of the scene before are dropped, then the tail pointers' part:
     * here and not at that scene's end, as its raster gives the pages back by them. */
    write_action(out, &n, 0x62c, state);
    write_action(out, &n, 0x634, state + PAGE);
    write_action(out, &n, 0x694, 2);
    write_action(out, &n, 0x698, 2);
    wait_event(out, &n, 0x240);
    write_action(out, &n, 0x234, state + 2u * PAGE);
    write_action(out, &n, 0x24c, 9);
    wait_event(out, &n, 0x100000);
    event_barrier(out, &n, 0x118, 0x114, 0x1000);
    write_action(out, &n, 0x274, 0);
    write_action(out, &n, 0x200, 1);
    *written = n;
    return SGX535_ENGINE121_OK;
}

size_t sgx545_engine_raster_build(const struct sgx535_engine121_raster *r,
                                  struct sgx535_engine121_action *out)
{
    /* the USE's caches first, the raster's start last */
    static const uint16_t raster_start[] = {0xa08, 0x43c, 0x428};
    size_t n = 0, i;

    /* A raster-only job walks a box of tiles, by its last one, and reads no region header. */
    write_action(out, &n, 0x404, r->no_ta ? 3u | r->order : 0);
    write_action(out, &n, 0x40c, 0);
    if (!r->in_split)
        write_action(out, &n, 0x658, 0);
    write_action(out, &n, 0x410,
                 r->no_ta ? (r->width - 1u) / TILE_WIDTH << 16 | (r->height - 1u) / TILE_HEIGHT
                          : 0);
    if (!r->no_ta) {
        write_action(out, &n, 0x408, r->regions);
        write_action(out, &n, 0x50c, r->next_regions);
    }
    write_action(out, &n, 0x63c, r->no_ta ? 0 : 3);
    cache_kicks(out, &n, 0xad4, 0x4b);
    for (i = 0; i < sizeof(raster_start) / sizeof(raster_start[0]); i++)
        write_action(out, &n, raster_start[i], 1);
    return n;
}

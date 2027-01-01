// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* A context's scene buffer (kernel/engine/poulsback_scene.c) on the vm suite's
 * CPU stand-ins (vm-mocks/), with the real address space under it: every
 * allocation and mapping failure of poulsback_scene_create unwinds without a
 * leak, a NULL access or a lost VM reference and returns its errno, a created
 * scene maps its pages at the lowest free 1 MiB slot and its last put frees
 * them, a slot an old scene still holds is skipped, and a
 * frozen space keeps them.
 * A failed pages array fails clean: no page pointer is loaded from the
 * NULL array. CPU evidence only. */
#include "../../kernel/memory/poulsback_vm.c"
#include "vm-mocks/poulsback_colour.h"
#define DEFINE_MUTEX(name) struct mutex name
#include "../../kernel/engine/poulsback_gpu.c"
#include "../../kernel/engine/poulsback_scene.c"

#include <stdio.h>

/* Endpoint ledger/fault injection only. The focused scene fixture executes the
 * actual production budget functions with scene/VM/context and concurrency. */
static u64 reserved_bytes;
static unsigned charges, uncharges;
static int charge_error;
int poulsback_bo_charge(u64 bytes)
{
    if (charge_error)
        return charge_error;
    reserved_bytes += bytes;
    charges++;
    return 0;
}
void poulsback_bo_uncharge(u64 bytes)
{
    if (bytes > reserved_bytes)
        abort();
    reserved_bytes -= bytes;
    uncharges++;
}
/* The bytes of scenes only jobs hold (their context is gone). */
static u64 jobs_only_bytes;
void poulsback_bo_scene_jobs_only(u64 bytes, bool only)
{
    if (!only && bytes > jobs_only_bytes)
        abort();
    jobs_only_bytes = only ? jobs_only_bytes + bytes : jobs_only_bytes - bytes;
}

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "scene check %u line %d: %s\n", checks, __LINE__, #x);                 \
        }                                                                                          \
    } while (0)

static const struct poulsback_gpu_programs *programs; /* of the core that the scenes are for */

static u32 pte_at(struct poulsback_vm *vm, u64 va)
{
    u32 pde, pte;
    poulsback_vm_peek(vm, va, &pde, &pte);
    return pte;
}

static unsigned nodes(const struct poulsback_vm *vm)
{
    unsigned n = 0;
    for (unsigned i = 0; i < MOCK_MM_NODES; i++)
        n += vm->mm.nodes[i] != NULL;
    return n;
}

/* A failed create returns `error` and leaves the address space, its
 * references and every allocation as they were. */
/* The engine's use of the region array: each page stored, then flushed. */
static u32 empty_write(struct poulsback_scene *scene, u32 width, u32 height)
{
    u32 box, page, offset,
        n = poulsback_scene_empty_pages(scene, width, height, &box, &page, &offset);
    for (; n; n--, page++)
        clflush_cache_range(poulsback_scene_empty_page(scene, box, offset, page), PAGE_SIZE);
    return offset;
}

/* The scene records a complete table of tile box BOX (its offset), or 0. */
static u32 empty_holds(const struct poulsback_scene *scene, u32 box)
{
    for (u32 i = 0; i < POULSBACK_SCENE_EMPTY_SLOTS; i++)
        if (scene->empty_slot[i].box == box)
            return scene->empty_slot[i].offset;
    return 0;
}

/* The table at OFFSET is exactly TX x TY EMPTY headers in rows, the last LASTREGION. */
static bool empty_table_is(const struct poulsback_scene *scene, u32 offset, u32 tx, u32 ty)
{
    for (u32 t = 0; t < tx * ty; t++)
        for (u32 k = 0; k < 3; k++) {
            u32 at = offset + (t * 3 + k) * 4;
            u32 w = ((const u32 *)page_address(scene->pages[at / PAGE_SIZE]))[at % PAGE_SIZE / 4];
            u32 want = k ? 0
                         : 0x08000000u | (t == tx * ty - 1 ? 0x80000000u : 0) |
                               2u * (t % tx) << 16 | 2u * (t / tx);
            if (w != want)
                return false;
        }
    return true;
}

static void fails_clean(struct poulsback_vm *vm, int error)
{
    unsigned pages = mock_pages_live, kv = mock_kv_live, n = nodes(vm);
    u64 budget = reserved_bytes;
    int ref = vm->ref.refcount;
    struct poulsback_scene *scene = poulsback_scene_create(vm, programs);
    CHECK(IS_ERR(scene) && PTR_ERR(scene) == error);
    CHECK(mock_pages_live == pages && mock_kv_live == kv && vm->ref.refcount == ref);
    CHECK(reserved_bytes == budget && nodes(vm) == n);
}

int main(void)
{
    struct poulsback_vm *vm = poulsback_vm_create(&poulsback_sgx535), *held;
    struct poulsback_scene *scene, *other, *slots[64];
    struct sgx535_engine121_scene sizes;
    u32 count, empty, i;
    unsigned pages;

    programs = poulsback_sgx535.programs;
    CHECK(vm && !sgx535_engine121_scene_build(POULSBACK_SUBMIT_MAX_SIZE, POULSBACK_SUBMIT_MAX_SIZE,
                                              &sizes));
    /* the scene, then the DPM state table's page */
    /* both region-header arrays, page aligned, then the raster-only array of
     * 128 x 128 headers of 12 bytes, then the state table's page */
    empty = (u32)DIV_ROUND_UP(sgx535_engine121_scene_bytes(&sizes, 2), PAGE_SIZE) * PAGE_SIZE;
    count = (u32)DIV_ROUND_UP(empty + 128u * 128u * 12u, PAGE_SIZE) + 1;
    CHECK((u64)count * PAGE_SIZE <= POULSBACK_VM_SCENE_SLOT - PAGE_SIZE);
    CHECK((u64)count * PAGE_SIZE <= POULSBACK_VM_SCENE_SLOT);
    CHECK(count > 2);
    /* 2048 is the maximum, and its layout is 2047's (128 x 128 tiles either way); only
     * the pixel end fields (word 6) differ, so the scene slot is unchanged. */
    {
        struct sgx535_engine121_scene old;
        CHECK(POULSBACK_SUBMIT_MAX_SIZE == 2048 && !sgx535_engine121_scene_build(2047, 2047, &old));
        CHECK(old.allocation_bytes == sizes.allocation_bytes &&
              old.clear_page_start == sizes.clear_page_start &&
              old.clear_page_count == sizes.clear_page_count &&
              sgx535_engine121_scene_bytes(&old, 2) == sgx535_engine121_scene_bytes(&sizes, 2));
        for (i = 0; i < 16; i++)
            CHECK(i == 6 || old.words[i] == sizes.words[i]);
        CHECK(sgx535_engine121_scene_build(2049, 2048, &old) &&
              sgx535_engine121_scene_build(2048, 2049, &old));
    }

    /* Failed reservation never owns a charge; successful reservation before
     * page-array publication must roll back even while count is still0. */
    charge_error = -ENOSPC;
    fails_clean(vm, -ENOSPC);
    CHECK(!reserved_bytes && !charges && !uncharges);
    charge_error = 0;
    unsigned before_charge = charges, before_uncharge = uncharges;
    /* The pages array's allocation fails: no load from a NULL array. */
    mock_kvcalloc_fail = true;
    fails_clean(vm, -ENOMEM);
    mock_kvcalloc_fail = false;
    CHECK(charges == before_charge + 1 && uncharges == before_uncharge + 1 && !reserved_bytes);
    /* Each page, first to last, then the page table the mapping needs. */
    for (i = 1; i <= count + 1; i++) {
        mock_page_fail_in = i;
        fails_clean(vm, -ENOMEM);
        mock_page_fail_in = 0;
    }

    /* A scene maps its pages at the lowest free slot; its last put unmaps
     * and frees. */
    pages = mock_pages_live;
    scene = poulsback_scene_create(vm, programs);
    CHECK(!IS_ERR(scene) && scene->count == count && scene->vm == vm && vm->ref.refcount == 2);
    CHECK(scene->accounted_bytes == (u64)count * PAGE_SIZE &&
          reserved_bytes == scene->accounted_bytes);
    CHECK(drm_mm_node_allocated(&scene->node) && scene->node.start == POULSBACK_VM_SCENE_VA);
    for (i = 0; scene && i < count; i++) {
        u32 word;
        CHECK(!poulsback_vm_pte(page_to_phys(scene->pages[i]), 0, &word) &&
              pte_at(vm, scene->node.start + (u64)i * PAGE_SIZE) == word);
    }
    CHECK(mock_pages_live == pages + count + 1); /* its pages and their table */
    /* The DPM state table: the start of the last page, mapped and zeroed. */
    CHECK(scene &&
          poulsback_scene_state_table(scene) == scene->node.start + (u64)(count - 1) * PAGE_SIZE);
    CHECK(scene && !(poulsback_scene_state_table(scene) & 15u));
    if (scene) {
        const unsigned char *table = page_address(scene->pages[count - 1]);
        for (i = 0; i < 0x88; i++)
            CHECK(!table[i]);
    }
    /* The raster-only region array: page aligned after both arrays, one EMPTY
     * header per tile in rows, X and Y in 8-pixel units, the last LASTREGION;
     * rewritten only for another tile box. */
    if (scene) {
        static const u32 small[6][3] = {{0x08000000u, 0, 0}, {0x08020000u, 0, 0},
                                        {0x08040000u, 0, 0}, {0x08000002u, 0, 0},
                                        {0x08020002u, 0, 0}, {0x88040002u, 0, 0}};
        const u32 *words = (const u32 *)page_address(scene->pages[empty / PAGE_SIZE]);
        CHECK(scene->empty_offset == empty && scene->empty_end == empty &&
              !empty_holds(scene, 0x10001u));
        CHECK(empty_write(scene, 40, 20) == empty); /* 3 x 2 tiles */
        CHECK(!memcmp(words, small, sizeof(small)) && !words[18]);
        ((u32 *)words)[1] = 0xdeadbeefu;
        CHECK(empty_write(scene, 48, 32) == empty); /* the same box */
        CHECK(words[1] == 0xdeadbeefu);
        ((u32 *)words)[1] = 0;
        /* 32 x 32 tiles: the next cache line after the first table, which stays */
        CHECK(empty_write(scene, 512, 512) == empty + 128u);
        CHECK(!memcmp(words, small, sizeof(small)) && empty_table_is(scene, empty + 128u, 32, 32) &&
              empty_holds(scene, 3u | 2u << 16) == empty &&
              empty_holds(scene, 32u | 32u << 16) == empty + 128u);
        /* A mip chain (512 .. 32) after it: every box resident at once,
         * a second pass stores nothing */
        {
            static const u32 px[] = {512, 256, 128, 64, 32};
            u32 at[5], i2, j;
            for (i2 = 0; i2 < 5; i2++)
                at[i2] = empty_write(scene, px[i2], px[i2]);
            for (i2 = 0; i2 < 5; i2++) {
                CHECK(!(at[i2] % 64u) && empty_table_is(scene, at[i2], px[i2] / 16, px[i2] / 16) &&
                      empty_holds(scene, px[i2] / 16 * 0x10001u) == at[i2]);
                for (j = 0; j < i2; j++)
                    CHECK(at[j] != at[i2]);
            }
            for (i2 = 0; i2 < 5; i2++) {
                u32 box, first, offset;
                CHECK(!poulsback_scene_empty_pages(scene, px[i2], px[i2], &box, &first, &offset) &&
                      offset == at[i2] && first == at[i2] / PAGE_SIZE);
            }
            CHECK(empty_holds(scene, 3u | 2u << 16) == empty);
        }
        /* a page at a time: the box is recorded only with its last page; the stored
         * page forgets the tables it overwrites, the others stay */
        {
            u32 box, first, offset,
                n = poulsback_scene_empty_pages(scene, 2048, 2048, &box, &first, &offset);
            CHECK(n == 48 && first == empty / PAGE_SIZE && offset == empty &&
                  box == (128u | 128u << 16));
            CHECK(poulsback_scene_empty_page(scene, box, offset, first) == words);
            CHECK(!empty_holds(scene, 3u | 2u << 16) && !empty_holds(scene, 32u | 32u << 16) &&
                  !empty_holds(scene, box) && empty_holds(scene, 16u | 16u << 16) &&
                  poulsback_scene_empty_pages(scene, 2048, 2048, &box, &first, &offset) == 48);
        }
        CHECK(empty_write(scene, 2048, 2048) == empty); /* the largest fills the area */
        CHECK(empty_holds(scene, 128u | 128u << 16) == empty &&
              !empty_holds(scene, 16u | 16u << 16) &&
              scene->empty_end == empty + 128u * 128u * 12u);
        {
            u32 at = empty + (128u * 128u - 1u) * 12u;
            CHECK(at + 12u <= (count - 1) * PAGE_SIZE &&
                  ((const u32 *)page_address(scene->pages[at / PAGE_SIZE]))[at % PAGE_SIZE / 4] ==
                      0x88fe00feu);
        }
        /* nothing fits after it: the next box starts the area again and the largest goes */
        CHECK(empty_write(scene, 64, 64) == empty && empty_table_is(scene, empty, 4, 4) &&
              !empty_holds(scene, 128u | 128u << 16));
        /* nine boxes: the ninth record takes the oldest slot, the table bytes stay */
        for (i = 1; i <= 9; i++)
            empty_write(scene, 16u * i, 16);
        CHECK(!empty_holds(scene, 4u | 4u << 16) && empty_holds(scene, 1u | 1u << 16) == 0 &&
              empty_holds(scene, 9u | 1u << 16) != 0 && empty_holds(scene, 2u | 1u << 16) != 0);
        CHECK(empty_table_is(scene, empty_holds(scene, 9u | 1u << 16), 9, 1));
    }
    /* A core whose raster-only jobs walk a box of tiles: no array for them, the state table's
     * page behind the scene. */
    CHECK(!poulsback_sgx545.programs->scene(POULSBACK_SUBMIT_MAX_SIZE, POULSBACK_SUBMIT_MAX_SIZE,
                                            &sizes));
    other = poulsback_scene_create(vm, poulsback_sgx545.programs);
    CHECK(!IS_ERR(other) && other->count == 0x43u + 1u &&
          sgx535_engine121_scene_bytes(&sizes, 2) == 0x43000u &&
          poulsback_scene_state_table(other) == other->node.start + 0x43000u);
    poulsback_scene_put(other);
    /* A recreated context's scene while the old one still retires takes the
     * next free slot. */
    other = poulsback_scene_create(vm, programs);
    CHECK(!IS_ERR(other) && vm->ref.refcount == 3 &&
          other->node.start == POULSBACK_VM_SCENE_VA + POULSBACK_VM_SCENE_SLOT);
    poulsback_scene_put(scene);
    CHECK(vm->ref.refcount == 2 && !pte_at(vm, POULSBACK_VM_SCENE_VA));
    /* With every slot taken the next one fails with -ENOSPC and unwinds. */
    for (i = 0; i < 63; i++) {
        slots[i] = poulsback_scene_create(vm, programs);
        CHECK(!IS_ERR(slots[i]));
    }
    fails_clean(vm, -ENOSPC);
    for (i = 0; i < 63; i++)
        if (!IS_ERR(slots[i]))
            poulsback_scene_put(slots[i]);
    poulsback_scene_put(other);
    CHECK(vm->ref.refcount == 1 && mock_pages_live == pages && !mock_kv_live);
    CHECK(!reserved_bytes && charges == uncharges);

    /* Its context lets it go while a job holds it: until the job's release
     * only jobs hold its bytes, which a charge over the budget may wait for.
     * One its context drops last is never counted. */
    scene = poulsback_scene_create(vm, programs);
    CHECK(scene != NULL);
    if (scene) {
        u64 bytes = scene->accounted_bytes;
        kref_get(&scene->ref); /* a job's */
        poulsback_scene_put_context(scene);
        CHECK(scene->jobs_only && jobs_only_bytes == bytes && reserved_bytes == bytes);
        poulsback_scene_put(scene); /* the job's release */
    }
    CHECK(!jobs_only_bytes && !reserved_bytes && vm->ref.refcount == 1);
    other = poulsback_scene_create(vm, programs);
    poulsback_scene_put_context(other);
    CHECK(!jobs_only_bytes && !reserved_bytes && vm->ref.refcount == 1);

    /* A job an SGX recovery retained holds its scene for good: never counted as
     * reclaimable, whether its context went before the retention or after. */
    scene = poulsback_scene_create(vm, programs);
    other = poulsback_scene_create(vm, programs);
    CHECK(scene != NULL && other != NULL);
    if (scene && other) {
        u64 bytes = scene->accounted_bytes;
        kref_get(&scene->ref);
        kref_get(&other->ref);
        poulsback_scene_put_context(scene);
        CHECK(jobs_only_bytes == bytes);
        poulsback_scene_retain(scene);
        CHECK(!scene->jobs_only && scene->retained && !jobs_only_bytes);
        poulsback_scene_retain(other);
        poulsback_scene_put_context(other);
        CHECK(!other->jobs_only && !jobs_only_bytes);
        poulsback_scene_put(scene);
        poulsback_scene_put(other);
    }
    CHECK(!jobs_only_bytes && !reserved_bytes && vm->ref.refcount == 1);

    /* A frozen address space keeps a scene's pages, node and PTEs (HOLD); the
     * scene drops only its address-space reference. */
    held = poulsback_vm_create(&poulsback_sgx535);
    scene = poulsback_scene_create(held, programs);
    CHECK(scene && held->ref.refcount == 2);
    poulsback_vm_freeze();
    pages = mock_pages_live;
    poulsback_scene_put(scene);
    CHECK(held->ref.refcount == 1 && mock_pages_live == pages);
    CHECK(reserved_bytes == scene->accounted_bytes && reserved_bytes == (u64)count * PAGE_SIZE);
    CHECK(drm_mm_node_allocated(&scene->node) && pte_at(held, POULSBACK_VM_SCENE_VA));

    poulsback_vm_put(vm);
    printf("scene: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}

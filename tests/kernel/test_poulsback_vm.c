// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The per-file address space (kernel/memory/poulsback_vm.c) on CPU stand-ins
 * (vm-mocks/): maps write PTEs and tables, unmaps clear and free them, and
 * after the loss's freeze an address space that existed before keeps every
 * PTE, table, page and its directory (HOLD), while one created after it
 * releases normally. CPU evidence only, never a GPU result. */
#define _POSIX_C_SOURCE 200809L
#include "../../kernel/memory/poulsback_vm.c"

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <time.h>

static unsigned checks, failures;
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        checks++;                                                                                  \
        if (!(x)) {                                                                                \
            failures++;                                                                            \
            fprintf(stderr, "vm check %u line %d: %s\n", checks, __LINE__, #x);                    \
        }                                                                                          \
    } while (0)

#define BO_VA 0x60000000ULL

/* What an address space takes from the core's profile. */
static const struct poulsback_gpu sgx535 = {.code_banks = {.windows = 6},
                                            .layout = &poulsback_vm_sgx535,
                                            .twod = true},
                                  sgx545 = {.code_banks = {.windows = 4},
                                            .layout = &poulsback_vm_sgx545};

/* The pages of one BO, owned by the test. */
struct bo {
    struct page *pages[2048];
    u32 count;
    struct drm_mm_node node;
};

static void bo_init(struct bo *bo, u32 count)
{
    memset(bo, 0, sizeof(*bo));
    bo->count = count;
    for (u32 i = 0; i < count; i++)
        bo->pages[i] = alloc_page(POULSBACK_VM_GFP);
}

static void bo_fini(struct bo *bo)
{
    for (u32 i = 0; i < bo->count; i++)
        __free_page(bo->pages[i]);
}

static u32 pte_of(struct poulsback_vm *vm, u64 va)
{
    u32 pde, pte;
    poulsback_vm_peek(vm, va, &pde, &pte);
    return pte;
}

static u32 pde_of(struct poulsback_vm *vm, u64 va)
{
    u32 pde, pte;
    poulsback_vm_peek(vm, va, &pde, &pte);
    return pde;
}

/* Every page of the BO mapped at its node with a valid PTE for its page. */
static int mapped(struct poulsback_vm *vm, const struct bo *bo, int snooped)
{
    for (u32 i = 0; i < bo->count; i++) {
        u32 word;
        if (poulsback_vm_pte(page_to_phys(bo->pages[i]), snooped ? POULSBACK_VM_PTE_SNOOPED : 0,
                             &word) ||
            pte_of(vm, bo->node.start + (u64)i * PAGE_SIZE) != word)
            return 0;
    }
    return 1;
}

static void kept(u32 *maps, u64 *bytes, u32 *spaces)
{
    poulsback_vm_kept(maps, bytes, spaces);
}

/* What the engine's invalidation saw: BO_VA's PDE and PTE, and the live pages
 * (an unlinked table must still be one of them). */
static struct {
    struct poulsback_vm *vm;
    u32 pde, pte, pages, calls;
    int result;
} inval;

static int inval_seen(struct poulsback_vm *vm)
{
    if (vm != inval.vm)
        abort();
    inval.calls++;
    poulsback_vm_peek(vm, BO_VA, &inval.pde, &inval.pte);
    inval.pages = mock_pages_live;
    return inval.result;
}

/* PTEs go in runs: a fill flushes one cache line of PTEs at a time, a clear
 * one run per table, and a clear that empties several tables invalidates once
 * before freeing them all. The GPU reads the tables without snooping, so every
 * word written is in a flush. */
static void pte_runs(void)
{
    static struct bo big;
    u64 bytes = mock_flush_bytes;
    struct poulsback_vm *vm = poulsback_vm_create(&sgx535);
    unsigned flushes, invals, video, base;
    /* The directory, the 2D scratch page and its table, whose PDE and PTE are words of their own. */
    CHECK(mock_flush_bytes - bytes == 3 * PAGE_SIZE + 2 * sizeof(u32));
    bo_init(&big, 1100); /* 1024 + 76 pages: two tables */
    base = mock_pages_live;
    flushes = mock_flushes;
    bytes = mock_flush_bytes;
    CHECK(!poulsback_vm_map(vm, POULSBACK_VM_GENERAL, PAGE_SIZE, big.pages, big.count, true,
                            &big.node));
    CHECK(big.node.start == BO_VA && mapped(vm, &big, 1));
    /* 69 runs of up to 16 PTEs, plus a table page and its PDE per table. */
    CHECK(mock_flushes - flushes == 69 + 2 * 2 && mock_pages_live == base + 2);
    CHECK(mock_flush_bytes - bytes == (1100 + 2) * sizeof(u32) + 2 * PAGE_SIZE);
    flushes = mock_flushes;
    bytes = mock_flush_bytes;
    invals = mock_invalidations;
    video = mock_video_unmaps;
    CHECK(poulsback_vm_unmap(vm, &big.node));
    /* One clear run and one PDE per table; one invalidation, of which the video unit is told
     * too; both tables go. */
    CHECK(mock_flushes - flushes == 2 + 2 && mock_invalidations - invals == 1 &&
          mock_video_unmaps - video == 1);
    CHECK(mock_flush_bytes - bytes == (1100 + 2) * sizeof(u32));
    CHECK(mock_pages_live == base && !pde_of(vm, BO_VA) && !pde_of(vm, BO_VA + (4ULL << 20)));
    poulsback_vm_put(vm);
    bo_fini(&big);
}

/* An unmap withdraws the translation from the GPU before its pages or table
 * may go: the engine invalidates after the PTEs and the PDE are cleared and
 * before the table is freed, and a failed invalidation (HOLD) keeps the node,
 * the table and the pages. */
static void unmap_invalidates(void)
{
    static struct bo first, second;
    struct poulsback_vm *vm = poulsback_vm_create(&sgx535);
    u32 maps0, maps, spaces0, spaces, base;
    u64 bytes0, bytes;
    bo_init(&first, 2);
    bo_init(&second, 1);
    memset(&inval, 0, sizeof(inval));
    inval.vm = vm;
    mock_invalidate_hook = inval_seen;
    CHECK(!poulsback_vm_map(vm, POULSBACK_VM_GENERAL, PAGE_SIZE, first.pages, first.count, true,
                            &first.node));
    CHECK(!poulsback_vm_map(vm, POULSBACK_VM_GENERAL, PAGE_SIZE, second.pages, second.count, true,
                            &second.node));
    CHECK(first.node.start == BO_VA && !inval.calls);

    /* The table still maps the second BO: one invalidation, PTE already 0. */
    base = mock_pages_live;
    CHECK(poulsback_vm_unmap(vm, &first.node));
    CHECK(inval.calls == 1 && inval.pde && !inval.pte && mock_pages_live == base);
    CHECK(mapped(vm, &second, 1));

    /* The last mapping of the table: invalidated with the PDE cleared and the
     * table still allocated; freed after it. */
    inval.calls = 0;
    CHECK(poulsback_vm_unmap(vm, &second.node));
    CHECK(inval.calls == 1 && !inval.pde && !inval.pte && inval.pages == base);
    CHECK(mock_pages_live == base - 1);

    /* A failed invalidation: the unmap reports a kept mapping, its node and
     * table stay, the PTEs stay clear. */
    CHECK(!poulsback_vm_map(vm, POULSBACK_VM_GENERAL, PAGE_SIZE, first.pages, first.count, true,
                            &first.node));
    kept(&maps0, &bytes0, &spaces0);
    base = mock_pages_live;
    inval.calls = 0;
    inval.result = -EIO;
    CHECK(!poulsback_vm_unmap(vm, &first.node));
    CHECK(inval.calls == 1 && drm_mm_node_allocated(&first.node) && !pte_of(vm, BO_VA));
    CHECK(mock_pages_live == base);
    kept(&maps, &bytes, &spaces);
    CHECK(maps == maps0 + 1 && bytes == bytes0 + 2 * PAGE_SIZE && spaces == spaces0);
    mock_invalidate_hook = NULL;
    /* Its release keeps the space that still holds the node, with a warning. */
    poulsback_vm_put(vm);
    bo_fini(&second); /* the kept mapping keeps the first BO's pages */
}

/* Actual source on real CPU locks. A bounded handshake forces both orders
 * of the IRQ snapshot versus the process-context last-table unmap. */
static struct {
    struct poulsback_vm *vm;
    struct drm_mm_node node;
    struct page *data, *table;
    void *dir_word;
    u32 pde, pte, read_pde, read_pte;
    unsigned mode;
    atomic_uint stage, samples;
    atomic_bool stop;
} race;
static _Thread_local unsigned race_role;

static void await_stage(unsigned stage)
{
    struct timespec begin, now;
    if (clock_gettime(CLOCK_MONOTONIC, &begin))
        abort();
    while (atomic_load_explicit(&race.stage, memory_order_acquire) < stage) {
        sched_yield();
        if (clock_gettime(CLOCK_MONOTONIC, &now) || now.tv_sec - begin.tv_sec > 5) {
            fputs("vm snapshot interleaving timed out\n", stderr);
            abort();
        }
    }
}

static void reader_at_table(const struct page *page)
{
    if (race_role != 1 || page != race.table)
        return;
    if (mock_raw_depth != 1 || !mock_irq_depth)
        abort();
    atomic_store_explicit(&race.stage, 1, memory_order_release);
    /* Require the snapshot lock before allowing the writer to proceed.
     * A missing lock fails here without reading retired storage. */
    await_stage(2);
}

static void writer_at_lock(void)
{
    if (race_role == 2)
        atomic_store_explicit(&race.stage, 2, memory_order_release);
}

static void writer_after_detach(void *address)
{
    if (race_role == 2 && address == race.dir_word) {
        atomic_store_explicit(&race.stage, 1, memory_order_release);
        await_stage(2); /* Reader sees detached metadata before the free. */
    }
}

static void *snapshot_reader(void *unused)
{
    (void)unused;
    race_role = 1;
    if (race.mode == 2)
        await_stage(1);
    do {
        u32 pde, pte;
        mock_in_irq = true;
        poulsback_vm_peek(race.vm, BO_VA, &pde, &pte);
        mock_in_irq = false;
        if (mock_irq_depth || mock_raw_depth || (!pde && pte) || (pte && pte != race.pte))
            abort();
        race.read_pde = pde;
        race.read_pte = pte;
        atomic_fetch_add_explicit(&race.samples, 1, memory_order_relaxed);
        if (race.mode != 1)
            atomic_store_explicit(&race.stage, race.mode == 2 ? 2 : 1, memory_order_release);
    } while (race.mode == 3 && !atomic_load_explicit(&race.stop, memory_order_acquire));
    return NULL;
}

static void *snapshot_writer(void *unused)
{
    (void)unused;
    race_role = 2;
    if (race.mode != 2)
        await_stage(1);
    for (unsigned i = 0; i < (race.mode == 3 ? 2000u : 1u); i++) {
        if (!poulsback_vm_unmap(race.vm, &race.node))
            abort();
        if (race.mode == 3 && poulsback_vm_map(race.vm, POULSBACK_VM_GENERAL, PAGE_SIZE, &race.data,
                                               1, true, &race.node))
            abort();
    }
    if (race.mode == 1)
        atomic_store_explicit(&race.stage, 3, memory_order_release);
    atomic_store_explicit(&race.stop, true, memory_order_release);
    return NULL;
}

static void snapshot_concurrency(void)
{
    unsigned base = mock_pages_live;
    for (unsigned mode = 1; mode <= 3; mode++) {
        pthread_t reader, writer;
        race.mode = mode;
        race.vm = poulsback_vm_create(&sgx535);
        race.data = alloc_page(POULSBACK_VM_GFP);
        memset(&race.node, 0, sizeof(race.node));
        CHECK(race.vm && !poulsback_vm_map(race.vm, POULSBACK_VM_GENERAL, PAGE_SIZE, &race.data, 1,
                                           true, &race.node));
        poulsback_vm_peek(race.vm, BO_VA, &race.pde, &race.pte);
        race.table = race.vm->tables[poulsback_vm_pde_index(BO_VA)];
        race.dir_word = &table_words(race.vm->directory)[poulsback_vm_pde_index(BO_VA)];
        atomic_init(&race.stage, 0);
        atomic_init(&race.samples, 0);
        atomic_init(&race.stop, false);
        mock_page_address_hook = mode == 1 ? reader_at_table : NULL;
        mock_before_raw_lock = mode == 1 ? writer_at_lock : NULL;
        mock_flush_hook = mode == 2 ? writer_after_detach : NULL;
        if (pthread_create(&reader, NULL, snapshot_reader, NULL) ||
            pthread_create(&writer, NULL, snapshot_writer, NULL) || pthread_join(reader, NULL) ||
            pthread_join(writer, NULL))
            abort();
        mock_page_address_hook = NULL;
        mock_before_raw_lock = NULL;
        mock_flush_hook = NULL;
        CHECK(atomic_load_explicit(&race.samples, memory_order_relaxed) > 0);
        if (mode == 1)
            CHECK(race.read_pde == race.pde && race.read_pte == race.pte);
        if (mode == 2)
            CHECK(!race.read_pde && !race.read_pte);
        if (mode == 3)
            CHECK(poulsback_vm_unmap(race.vm, &race.node));
        CHECK(!pde_of(race.vm, BO_VA) && !pte_of(race.vm, BO_VA));
        poulsback_vm_put(race.vm);
        __free_page(race.data);
        CHECK(mock_pages_live == base);
    }
}

/* A wedge during an unmap's clear: the engine freezes the VM layer and, no
 * longer ready, invalidates nothing and returns 0. */
static int wedge_during_clear(struct poulsback_vm *vm)
{
    (void)vm;
    poulsback_vm_freeze();
    return 0;
}

/* A video HOLD holds the one space MSVDX's directory names (poulsback_vm_hold):
 * that space keeps its PTEs, tables and directory like a frozen one, while the
 * VM layer stays unfrozen and every other space, old or new, maps, unmaps and
 * releases normally. The kept counters return to zero afterwards. */
static void hold_alone(void)
{
    static struct bo v, o;
    struct poulsback_vm *video_vm = poulsback_vm_create(&sgx535),
                        *other = poulsback_vm_create(&sgx535);
    u32 maps, spaces, base_pages;
    u64 bytes;

    bo_init(&v, 2);
    bo_init(&o, 2);
    CHECK(!poulsback_vm_map(video_vm, POULSBACK_VM_GENERAL, PAGE_SIZE, v.pages, v.count, true,
                            &v.node));
    CHECK(
        !poulsback_vm_map(other, POULSBACK_VM_GENERAL, PAGE_SIZE, o.pages, o.count, true, &o.node));
    poulsback_vm_hold(video_vm);
    CHECK(poulsback_vm_held(video_vm) && !poulsback_vm_frozen() && !poulsback_vm_held(other));

    /* The held space keeps its mapping; the other one unmaps normally. */
    CHECK(!poulsback_vm_unmap(video_vm, &v.node));
    CHECK(drm_mm_node_allocated(&v.node) && mapped(video_vm, &v, 1));
    CHECK(poulsback_vm_unmap(other, &o.node) && !pte_of(other, BO_VA) && !pde_of(other, BO_VA));
    kept(&maps, &bytes, &spaces);
    CHECK(maps == 1 && bytes == 2 * PAGE_SIZE && !spaces);

    /* A space created after the hold is not held, and releases normally. */
    {
        struct poulsback_vm *late = poulsback_vm_create(&sgx535);
        CHECK(late && !poulsback_vm_held(late));
        base_pages = mock_pages_live;
        poulsback_vm_put(late);
        CHECK(mock_pages_live < base_pages);
    }
    base_pages = mock_pages_live;
    poulsback_vm_put(other);
    CHECK(mock_pages_live < base_pages);
    base_pages = mock_pages_live;
    poulsback_vm_put(video_vm); /* kept whole: MSVDX may still walk it */
    kept(&maps, &bytes, &spaces);
    CHECK(spaces == 1 && mock_pages_live == base_pages && !poulsback_vm_frozen());
    vm_kept_maps.counter = vm_kept_pages.counter = vm_kept_spaces.counter = 0;
    bo_fini(&o);
}

/* The HOLD decision (here the video's hold of one space) lands on
 * another CPU just before a PDE or PTE store's lock. No store follows it: a map
 * publishes nothing and fails with -EIO, keeping its node over what it may have
 * stored; an unmap keeps the mapping with its PTEs; a link writes no PDE. */
static struct poulsback_vm *hold_store_vm;
static unsigned hold_store_at;
static void hold_store_hook(void)
{
    if (--hold_store_at)
        return;
    mock_before_raw_lock = NULL;
    poulsback_vm_hold(hold_store_vm);
}
static void hold_at_store(void)
{
    static struct bo m, n, k;
    struct poulsback_vm *vm;
    u32 index = 1000, pde = 0x1234U << 12 | 1U;
    unsigned base_pages;

    for (unsigned pass = 0; pass < 3; pass++) {
        vm = poulsback_vm_create(&sgx535);
        bo_init(&m, 2);
        CHECK(!poulsback_vm_map(vm, POULSBACK_VM_GENERAL, PAGE_SIZE, m.pages, m.count, true,
                                &m.node));
        hold_store_vm = vm;
        hold_store_at = 1; /* the store's table_lock is the next raw lock */
        mock_before_raw_lock = hold_store_hook;
        base_pages = mock_pages_live;
        if (pass == 0) {
            /* a map into the table M's map linked: its PTE run */
            bo_init(&n, 2);
            CHECK(poulsback_vm_map(vm, POULSBACK_VM_GENERAL, PAGE_SIZE, n.pages, n.count, true,
                                   &n.node) == -EIO);
            CHECK(drm_mm_node_allocated(&n.node) && !pte_of(vm, n.node.start) &&
                  !pte_of(vm, n.node.start + PAGE_SIZE));
            bo_fini(&n);
        } else if (pass == 1) {
            CHECK(!poulsback_vm_unmap(vm, &m.node));
            CHECK(drm_mm_node_allocated(&m.node) && pde_of(vm, BO_VA));
        } else {
            /* a fresh table's PDE (the depth class), then a device table's link */
            bo_init(&k, 1);
            CHECK(poulsback_vm_map(vm, POULSBACK_VM_DEPTH, PAGE_SIZE, k.pages, 1, true, &k.node) ==
                  -EIO);
            CHECK(!drm_mm_node_allocated(&k.node) && !pde_of(vm, k.node.start));
            bo_fini(&k);
            poulsback_vm_link(vm, &index, &pde, 1);
            CHECK(!table_words(vm->directory)[index]);
        }
        CHECK(!mock_before_raw_lock && poulsback_vm_held(vm) && mapped(vm, &m, 1));
        CHECK(mock_pages_live == base_pages);
        mock_before_raw_lock = NULL;
        poulsback_vm_put(vm); /* kept whole */
        vm_kept_maps.counter = vm_kept_pages.counter = vm_kept_spaces.counter = 0;
    }
    /* The HOLD lands after an unmap's PTE run (its table_lock and the
     * hold lock), before the emptied table's unlink: the PDE and the table stay,
     * no page is freed. */
    vm = poulsback_vm_create(&sgx535);
    bo_init(&m, 2);
    CHECK(!poulsback_vm_map(vm, POULSBACK_VM_GENERAL, PAGE_SIZE, m.pages, m.count, true, &m.node));
    u32 pde_before = pde_of(vm, BO_VA);
    hold_store_vm = vm;
    hold_store_at = 3;
    mock_before_raw_lock = hold_store_hook;
    base_pages = mock_pages_live;
    (void)poulsback_vm_unmap(vm, &m.node);
    CHECK(!mock_before_raw_lock && poulsback_vm_held(vm));
    CHECK(!pte_of(vm, BO_VA) && pde_of(vm, BO_VA) == pde_before && pde_before);
    CHECK(mock_pages_live == base_pages);
    mock_before_raw_lock = NULL;
    poulsback_vm_put(vm);
    vm_kept_maps.counter = vm_kept_pages.counter = vm_kept_spaces.counter = 0;
}

/* A space's links: made once, mapped nowhere by the space, gone with it; a failure leaves nothing. */
static void space_links(void)
{
    struct poulsback_vm *vm = poulsback_vm_create(&sgx535);
    const unsigned pages = mock_pages_live;
    const struct poulsback_vm_links *l;
    for (unsigned at = 1; at <= POULSBACK_VM_LINK_PAGES; at++) {
        mock_page_fail_in = at;
        CHECK(poulsback_vm_links_alloc(vm) == -ENOMEM && !poulsback_vm_links(vm) &&
              mock_pages_live == pages);
    }
    mock_page_fail_in = 0;
    CHECK(!poulsback_vm_links_alloc(vm) && mock_pages_live == pages + POULSBACK_VM_LINK_PAGES);
    l = poulsback_vm_links(vm);
    CHECK(!poulsback_vm_links_alloc(vm) && poulsback_vm_links(vm) == l && !l->whole &&
          mock_pages_live == pages + POULSBACK_VM_LINK_PAGES && !pde_of(vm, POULSBACK_VM_TABLE_VA));
    for (u32 i = 0; i < POULSBACK_VM_LINK_PAGES; i++) {
        u32 word;
        CHECK(!poulsback_vm_pte(page_to_phys(l->pages[i]), 0, &word) && l->ptes[i] == word);
    }
    poulsback_vm_put(vm);
    CHECK(mock_pages_live == pages - 3); /* directory, scratch page, its table */
}

/* The GPU may only read a CODE BO's pages (PTE bit 2), cached or not; every other class, a scene
 * and the 2D scratch page it may write. */
static void code_read_only(void)
{
    static const u32 classes[] = {POULSBACK_VM_GENERAL, POULSBACK_VM_PDS, POULSBACK_VM_CODE,
                                  POULSBACK_VM_DEPTH,   POULSBACK_VM_2D,  POULSBACK_VM_PARAMETER};
    struct poulsback_vm *vm = poulsback_vm_create(&sgx535);
    static struct bo m;
    bo_init(&m, 3);
    CHECK(pte_of(vm, POULSBACK_VM_2D_SCRATCH_VA) &&
          !(pte_of(vm, POULSBACK_VM_2D_SCRATCH_VA) & POULSBACK_VM_PTE_READ_ONLY));
    for (u32 i = 0; i < 2 * sizeof(classes) / sizeof(classes[0]); i++) {
        const u32 vm_class = classes[i / 2];
        const bool snooped = i % 2;
        CHECK(!poulsback_vm_map(vm, vm_class, PAGE_SIZE, m.pages, m.count, snooped, &m.node));
        for (u32 page = 0; page < m.count; page++) {
            u32 word;
            CHECK(!poulsback_vm_pte(page_to_phys(m.pages[page]),
                                    (snooped ? POULSBACK_VM_PTE_SNOOPED : 0) |
                                        (vm_class == POULSBACK_VM_CODE ? 4u : 0),
                                    &word));
            CHECK(pte_of(vm, m.node.start + (u64)page * PAGE_SIZE) == word);
        }
        CHECK(poulsback_vm_unmap(vm, &m.node));
    }
    CHECK(!poulsback_vm_map_scene(vm, m.pages, m.count, &m.node) && mapped(vm, &m, 0));
    CHECK(poulsback_vm_unmap(vm, &m.node));
    poulsback_vm_put(vm);
    bo_fini(&m);
}

/* A core with fewer code banks: its spaces' code ends with the last window that has one. */
static void code_windows(void)
{
    struct poulsback_vm *vm = poulsback_vm_create(&sgx545);
    static struct bo m[7];
    u32 i;

    for (i = 0; i < 7; i++)
        bo_init(&m[i], POULSBACK_VM_CODE_BANK / PAGE_SIZE);
    for (i = 0; i < 5; i++)
        CHECK(poulsback_vm_map(vm, POULSBACK_VM_CODE, POULSBACK_VM_CODE_BANK, m[i].pages,
                               m[i].count, false, &m[i].node) == (i < 4 ? 0 : -ENOSPC));
    /* only code is limited */
    CHECK(!poulsback_vm_map(vm, POULSBACK_VM_PDS, PAGE_SIZE, m[4].pages, m[4].count, false,
                            &m[4].node));
    for (i = 0; i < 5; i++)
        CHECK(poulsback_vm_unmap(vm, &m[i].node));
    poulsback_vm_put(vm);
    vm = poulsback_vm_create(&sgx535); /* all six */
    for (i = 0; i < 7; i++)
        CHECK(poulsback_vm_map(vm, POULSBACK_VM_CODE, POULSBACK_VM_CODE_BANK, m[i].pages,
                               m[i].count, false, &m[i].node) == (i < 6 ? 0 : -ENOSPC));
    for (i = 0; i < 6; i++)
        CHECK(poulsback_vm_unmap(vm, &m[i].node));
    poulsback_vm_put(vm);
    for (i = 0; i < 7; i++)
        bo_fini(&m[i]);
}

/* The core places the images: one mapping of the whole range fits exactly, and a full range answers
 * -ENOSPC. Only a space with a 2D core has the scratch page. */
static void images(const struct poulsback_gpu *gpu, u64 start, u32 count)
{
    const unsigned pages = mock_pages_live;
    struct poulsback_vm *vm = poulsback_vm_create(gpu);
    struct page **all = calloc(count, sizeof(*all)), *page = alloc_page(POULSBACK_VM_GFP);
    const u64 end = start + (u64)count * PAGE_SIZE;
    struct drm_mm_node node = {0}, more = {0}, third = {0};

    CHECK(vm && all && page);
    for (u32 i = 0; i < count; i++)
        all[i] = page;
    CHECK(!!pte_of(vm, 0xd0000000) == gpu->twod);
    CHECK(!poulsback_vm_map(vm, POULSBACK_VM_2D, PAGE_SIZE, all, count, false, &node));
    CHECK(node.start == start && pte_of(vm, start) && pte_of(vm, end - PAGE_SIZE) &&
          !pte_of(vm, end));
    CHECK(poulsback_vm_map(vm, POULSBACK_VM_2D, PAGE_SIZE, all, 1, false, &more) == -ENOSPC);
    /* Depth buffers have a range of their own, or share this one. */
    CHECK(poulsback_vm_map(vm, POULSBACK_VM_DEPTH, PAGE_SIZE, all, 1, false, &more) ==
          (gpu->twod ? 0 : -ENOSPC));
    CHECK(!gpu->twod || (more.start == 0x50000000 && poulsback_vm_unmap(vm, &more)));
    CHECK(poulsback_vm_unmap(vm, &node) && !pte_of(vm, start) && !pte_of(vm, end - PAGE_SIZE));
    CHECK(!!pte_of(vm, 0xd0000000) == gpu->twod);
    if (!gpu->twod) {
        /* Both classes fill the range together, and neither finds room then. */
        CHECK(!poulsback_vm_map(vm, POULSBACK_VM_DEPTH, PAGE_SIZE, all, 5120, false, &more));
        CHECK(!poulsback_vm_map(vm, POULSBACK_VM_2D, PAGE_SIZE, all, count - 5120, false, &node));
        CHECK(more.start == start && node.start == start + 5120 * PAGE_SIZE);
        CHECK(poulsback_vm_map(vm, POULSBACK_VM_2D, PAGE_SIZE, all, 1, false, &third) == -ENOSPC);
        CHECK(poulsback_vm_map(vm, POULSBACK_VM_DEPTH, PAGE_SIZE, all, 1, false, &third) ==
              -ENOSPC);
        CHECK(poulsback_vm_unmap(vm, &more) && poulsback_vm_unmap(vm, &node));
    }
    poulsback_vm_put(vm);
    __free_page(page);
    free(all);
    CHECK(mock_pages_live == pages);
}

int main(void)
{
    static struct bo a, b, c, d, s;
    struct drm_mm_node busy, scene, import, failed, late_node;
    struct poulsback_vm *vm, *held, *late;
    u32 maps, spaces, base_pages, warnings;
    u64 bytes;

    snapshot_concurrency();
    hold_alone();
    hold_at_store();
    space_links();
    code_read_only();
    code_windows();
    images(&sgx535, 0xd0001000, 0xfffe);
    images(&sgx545, 0xf0000000, 0xffff);

    /* Healthy: a map writes PTEs and a table, an unmap clears both. */
    vm = poulsback_vm_create(&sgx535);
    CHECK(vm && !poulsback_vm_frozen() && !poulsback_vm_held(vm));
    CHECK(pde_of(vm, POULSBACK_VM_2D_SCRATCH_VA) && pte_of(vm, POULSBACK_VM_2D_SCRATCH_VA));
    bo_init(&a, 3);
    base_pages = mock_pages_live;
    CHECK(poulsback_vm_map(vm, POULSBACK_VM_GENERAL, PAGE_SIZE, a.pages, 0, true, &a.node) ==
          -EINVAL);
    CHECK(!poulsback_vm_map(vm, POULSBACK_VM_GENERAL, PAGE_SIZE, a.pages, a.count, true, &a.node));
    CHECK(a.node.start == BO_VA && drm_mm_node_allocated(&a.node) && mapped(vm, &a, 1));
    CHECK(mock_pages_live == base_pages + 1); /* the table for BO_VA's 4 MiB */
    /* directory and tables below 4 GiB (32-bit directory base and PDEs) */
    CHECK((vm->directory->gfp & __GFP_DMA32) && vm->tables[poulsback_vm_pde_index(BO_VA)] &&
          (vm->tables[poulsback_vm_pde_index(BO_VA)]->gfp & __GFP_DMA32));
    CHECK(poulsback_vm_unmap(vm, &a.node));
    CHECK(!drm_mm_node_allocated(&a.node) && !pde_of(vm, BO_VA) && !pte_of(vm, BO_VA));
    CHECK(mock_pages_live == base_pages);
    /* A scene filling its whole 1 MiB slot is refused, one page less maps and leaves
     * the slot's last page unmapped. */
    bo_init(&s, (u32)(POULSBACK_VM_SCENE_SLOT / PAGE_SIZE));
    base_pages = mock_pages_live;
    CHECK(poulsback_vm_map_scene(vm, s.pages, s.count, &s.node) == -EINVAL);
    CHECK(!drm_mm_node_allocated(&s.node) && mock_pages_live == base_pages);
    CHECK(!poulsback_vm_map_scene(vm, s.pages, s.count - 1, &s.node) &&
          s.node.start == POULSBACK_VM_SCENE_VA &&
          pte_of(vm, POULSBACK_VM_SCENE_VA + (s.count - 2) * PAGE_SIZE) &&
          !pte_of(vm, POULSBACK_VM_SCENE_VA + (s.count - 1) * PAGE_SIZE));
    CHECK(poulsback_vm_unmap(vm, &s.node) && !pte_of(vm, POULSBACK_VM_SCENE_VA));
    CHECK(mock_pages_live == base_pages);
    bo_fini(&s);
    base_pages -= s.count;
    poulsback_vm_put(vm);
    CHECK(mock_pages_live == base_pages - 3); /* directory, scratch page, its table */

    /* A failed map clears what it wrote and frees the table it allocated:
     * 1025 pages need two tables, and the second allocation fails. */
    vm = poulsback_vm_create(&sgx535);
    bo_init(&b, 1025);
    base_pages = mock_pages_live;
    mock_page_fail_in = 2;
    CHECK(poulsback_vm_map(vm, POULSBACK_VM_GENERAL, PAGE_SIZE, b.pages, b.count, false, &b.node) ==
          -ENOMEM);
    mock_page_fail_in = 0;
    CHECK(!drm_mm_node_allocated(&b.node) && !pde_of(vm, BO_VA) && !pte_of(vm, BO_VA));
    CHECK(mock_pages_live == base_pages);
    poulsback_vm_put(vm);

    /* A mapping left at release (a kept one) keeps its
     * table and the directory, with a warning; the scratch page goes. */
    vm = poulsback_vm_create(&sgx535);
    base_pages = mock_pages_live;
    warnings = mock_warnings;
    CHECK(!poulsback_vm_map(vm, POULSBACK_VM_GENERAL, PAGE_SIZE, a.pages, a.count, true, &busy));
    poulsback_vm_put(vm);
    kept(&maps, &bytes, &spaces);
    CHECK(mock_warnings == warnings + 1 && spaces == 1 && !maps && !bytes);
    CHECK(mock_pages_live == base_pages - 1 && pte_of(vm, BO_VA) && pde_of(vm, BO_VA));

    /* The freeze: an address space created before it keeps every PTE, table
     * and node its unmaps would have cleared, and counts them. */
    held = poulsback_vm_create(&sgx535);
    bo_init(&c, 2);
    CHECK(
        !poulsback_vm_map(held, POULSBACK_VM_GENERAL, PAGE_SIZE, c.pages, c.count, true, &c.node));
    CHECK(!poulsback_vm_map_scene(held, a.pages, a.count, &scene) &&
          scene.start == POULSBACK_VM_SCENE_VA);

    /* The loss comes during an unmap's clear: the space keeps
     * the node, the table and the pages behind the cleared PTEs. */
    bo_init(&d, 1);
    CHECK(!poulsback_vm_map(held, POULSBACK_VM_GENERAL, PAGE_SIZE, d.pages, 1, true, &d.node));
    base_pages = mock_pages_live;
    mock_invalidate_hook = wedge_during_clear;
    CHECK(!poulsback_vm_unmap(held, &d.node));
    mock_invalidate_hook = NULL;
    CHECK(poulsback_vm_frozen() && poulsback_vm_held(held));
    CHECK(drm_mm_node_allocated(&d.node) && !pte_of(held, d.node.start) &&
          pde_of(held, d.node.start) && mock_pages_live == base_pages);
    kept(&maps, &bytes, &spaces);
    CHECK(maps == 1 && bytes == PAGE_SIZE && spaces == 1);

    base_pages = mock_pages_live;
    warnings = mock_warnings;
    CHECK(!poulsback_vm_unmap(held, &c.node));
    CHECK(drm_mm_node_allocated(&c.node) && mapped(held, &c, 1) && pde_of(held, BO_VA));
    CHECK(!poulsback_vm_unmap(held, &scene));
    CHECK(drm_mm_node_allocated(&scene) && pte_of(held, POULSBACK_VM_SCENE_VA));
    kept(&maps, &bytes, &spaces);
    CHECK(maps == 3 && bytes == 6 * PAGE_SIZE && spaces == 1);
    CHECK(mock_pages_live == base_pages);

    /* A map into a held space publishes nothing (BO_CREATE and a
     * handle's open refuse it first): -EIO, in a linked table its node kept
     * over the PTEs it would have written, and no new table linked. */
    CHECK(poulsback_vm_map(held, POULSBACK_VM_GENERAL, PAGE_SIZE, a.pages, 1, true, &import) ==
          -EIO);
    CHECK(drm_mm_node_allocated(&import) && !pte_of(held, import.start));
    CHECK(poulsback_vm_map(held, POULSBACK_VM_DEPTH, PAGE_SIZE, b.pages, b.count, false, &failed) ==
          -EIO);
    CHECK(!drm_mm_node_allocated(&failed) && !pde_of(held, 0x50000000ULL));
    CHECK(mock_pages_live == base_pages);

    /* A held space's release keeps its directory, tables, scratch page and
     * mappings, without a warning. */
    base_pages = mock_pages_live;
    poulsback_vm_put(held);
    kept(&maps, &bytes, &spaces);
    CHECK(spaces == 2 && mock_pages_live == base_pages && mock_warnings == warnings);
    CHECK(mapped(held, &c, 1) && pte_of(held, POULSBACK_VM_SCENE_VA) &&
          pte_of(held, POULSBACK_VM_2D_SCRATCH_VA) && drm_mm_node_allocated(&import));

    /* An address space created after the freeze is never named by a BIF slot:
     * it maps, unmaps and releases normally. */
    late = poulsback_vm_create(&sgx535);
    CHECK(!poulsback_vm_held(late));
    base_pages = mock_pages_live;
    CHECK(!poulsback_vm_map(late, POULSBACK_VM_GENERAL, PAGE_SIZE, c.pages, c.count, true,
                            &late_node));
    CHECK(poulsback_vm_unmap(late, &late_node) && !pte_of(late, BO_VA) && !pde_of(late, BO_VA));
    CHECK(mock_pages_live == base_pages);
    poulsback_vm_put(late);
    CHECK(mock_pages_live == base_pages - 3);
    kept(&maps, &bytes, &spaces);
    CHECK(maps == 3 && bytes == 6 * PAGE_SIZE && spaces == 2 && mock_warnings == warnings);

    bo_fini(&b);
    warnings = mock_warnings;
    unmap_invalidates();
    pte_runs();
    CHECK(mock_warnings == warnings + 1);
    printf("vm: %u checks, %u failures\n", checks, failures);
    return failures != 0;
}

// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The page pools as the module has them (kernel/memory/poulsback_colour.c and poulsback_wcpool.c),
 * linked together over a model of the kernel they call (pool-mocks/pool_model.h). The pools' own
 * logic is the `colour` and `wcpool` suites'. CPU evidence only. */
#include <sys/wait.h>
#include <unistd.h>

#include "poulsback_wcpool.h"
#include "pool_model.h"

/* --- What the tests share --- */

static struct drm_minor minor = {.debugfs_root = &debugfs_root};
static struct drm_device drm = {.dev = &vga.dev, .primary = &minor};

#define COLOUR "poulsback-colour"
#define WCPOOL "poulsback-wcpool"
#define BO_GFP (GFP_USER | __GFP_DMA32 | __GFP_ACCOUNT) /* BO_CREATE's */

/* A Poulsbo machine: INSTALLED MiB, the top 8 of them stolen (code 3), LOW MiB of low memory.
 * The registers' other bits are not the driver's. */
static void set_stolen(u32 code, u32 base_mib)
{
    const u16 gmch = (u16)(0xff8fU | code << 4);
    const u32 bsm = base_mib << 20 | 0x1U;

    memset(config, 0x5a, sizeof(config));
    memcpy(config + 0x52, &gmch, sizeof(gmch));
    memcpy(config + 0x5c, &bsm, sizeof(bsm));
}

static void poulsbo(u32 installed, u32 low)
{
    bridge.vendor = 0x8086;
    bridge.device = 0x8100;
    set_stolen(3, installed - 8);
    ram.totalram = (installed - 36UL) << 8;
    ram.totalhigh = ram.totalram - ((unsigned long)low << 8);
}

static void firmware(const char *vendor, const char *product, const char *board)
{
    identity[DMI_SYS_VENDOR] = vendor;
    identity[DMI_PRODUCT_NAME] = product;
    identity[DMI_BOARD_NAME] = board;
}

/* The debugfs file's text. */
static char text[8192];
static const char *placement(void)
{
    struct inode inode = {0};
    struct file file = {0};
    loff_t at = 0;

    assert(!placement_fops->open(&inode, &file));
    assert(placement_fops->read(&file, text, sizeof(text), &at) > 0);
    assert(!placement_fops->release(&inode, &file));
    return text;
}

/* The number after KEY in the one line that starts with LINE; KEY is there once. */
static u64 value(const char *line, const char *key)
{
    const size_t length = strlen(line);
    char *row, *rows, *word, *words, *number = NULL;

    placement();
    for (row = strtok_r(text, "\n", &rows); row; row = strtok_r(NULL, "\n", &rows)) {
        if (strncmp(row, line, length) || row[length] != ' ')
            continue;
        for (word = strtok_r(row, " ", &words); word; word = strtok_r(NULL, " ", &words))
            if (!strcmp(word, key)) {
                assert(!number);
                number = strtok_r(NULL, " ", &words);
                assert(number);
            }
    }
    assert(number);
    return strtoull(number + (*number == 'A'), NULL, 0);
}

static void expect(const char *line, const char *key, u64 number)
{
    const u64 is = value(line, key);

    if (is != number)
        fprintf(stderr, "%s: %s is %llu, expected %llu\n", line, key, is, number);
    assert(is == number);
}

static bool zeroed(const struct page *page)
{
    return !memcmp(page_address(page), zeroes, PAGE_SIZE);
}

/* COUNT pages the caller owns alone, zeroed; it then writes to them. */
static void take_over(struct page **pages, u32 count, bool wc)
{
    for (u32 i = 0; i < count; i++) {
        assert(pages[i]->used && pages[i]->refs == 1 && !pages[i]->order && pages[i]->wc == wc);
        assert(zeroed(pages[i]));
        memset(page_address(pages[i]), JUNK, PAGE_SIZE);
    }
}

static struct page **pages_of(enum poulsback_colour_class cls, u32 count, gfp_t gfp)
{
    struct page **pages = poulsback_colour_alloc_pages(cls, count, gfp);

    assert(pages);
    take_over(pages, count, false);
    return pages;
}

/* The colour bits MASK of every page are IS. */
static void expect_colour(struct page **pages, u32 count, u64 mask, u64 is)
{
    for (u32 i = 0; i < count; i++)
        assert((page_to_pfn(pages[i]) & mask) == is);
}

struct bo {
    enum poulsback_colour_class cls;
    u32 count;
    struct page **pages;
};

static struct bo create(enum poulsback_colour_class cls, u32 count)
{
    struct bo bo = {cls, count, NULL};

    assert(!poulsback_wcpool_alloc(cls, count, BO_GFP, &bo.pages));
    assert(!unflushed);
    take_over(bo.pages, count, true);
    return bo;
}

static void destroy(struct bo *bo)
{
    assert(!poulsback_wcpool_free(bo->cls, bo->pages, bo->count));
    bo->pages = NULL;
}

/* The end of every test: nothing is left but the pages and arrays a failed restore holds. */
static void unloaded(u32 held_pages, unsigned int held_arrays)
{
    poulsback_colour_fini();
    assert(used == held_pages && arrays == held_arrays);
    assert(held_pages || !wc_pages);
    assert(!shrinkers[0] && !shrinkers[1] && !armed);
    assert(!spins && !mutexes && !rcu && !bridge_refs && !readers);
    assert(!strcmp(placement(), "enabled 0\n"));
}

/* --- The tests, each in a module of its own (main) --- */

/* Without the pools a request goes to the page allocator, with a warning, and comes zeroed. */
static void test_before_init(void)
{
    struct page **pages, *none[2] = {NULL, NULL};
    struct bo bo;

    poulsback_colour_fini();
    assert(!strcmp(placement(), "enabled 0\n") && !warnings);

    pages = pages_of(POULSBACK_COLOUR_DISPLAY, 5, BO_GFP);
    assert(warnings == 1 && used == 5);
    poulsback_colour_free_pages(pages, 5);
    assert(!used && !arrays);

    page_fail_in = 3;
    assert(!poulsback_colour_alloc_pages(POULSBACK_COLOUR_GPU, 5, BO_GFP));
    array_fail_in = 1;
    assert(!poulsback_colour_alloc_pages(POULSBACK_COLOUR_GPU, 5, BO_GFP));
    assert(!poulsback_colour_alloc_pages(POULSBACK_COLOUR_GPU, 0, BO_GFP));
    poulsback_colour_free_pages(NULL, 5);
    poulsback_colour_put_pages(none, 2);
    assert(!used && !arrays);

    bo = create(POULSBACK_COLOUR_GPU, 3);
    destroy(&bo);
    assert(!used && !armed && !problems);
    unloaded(0, 0);
}

/* Only the SCH bridge 8086:8100 at 0:0.0 turns placement on. Off, pages come one by one from the
 * page allocator, whatever their colour, no colour cache is kept and the WC pool has one class. */
static void test_bridge(void)
{
    static const struct {
        u16 vendor, device;
        bool absent, on;
    } bridges[] = {
        {0x8086, 0x8100, false, true},
        {0x8086, 0x8100, true, false},
        {0x8086, 0x8101, false, false},
        {0x1106, 0x8100, false, false},
    };

    for (u32 i = 0; i < ARRAY_SIZE(bridges); i++) {
        const u32 allocs = page_allocs;
        struct page **pages;
        struct bo bo;
        char name[32];

        poulsbo(2048, 880);
        bridge.vendor = bridges[i].vendor;
        bridge.device = bridges[i].device;
        bridge_absent = bridges[i].absent;
        poulsback_colour_init(&drm);
        expect("enabled", "enabled", bridges[i].on);
        snprintf(name, sizeof(name), " bridge %04x:%04x ", bridge_absent ? 0 : bridge.vendor,
                 bridge_absent ? 0 : bridge.device);
        assert(strstr(placement(), name));
        assert(shrinker(WCPOOL) && !shrinker(COLOUR) == !bridges[i].on);
        if (!bridges[i].on) {
            pages = pages_of(POULSBACK_COLOUR_DISPLAY, 300, BO_GFP);
            assert(page_allocs - allocs == 300);
            poulsback_colour_free_pages(pages, 300);
            assert(!used);
            bo = create(POULSBACK_COLOUR_DISPLAY, 4);
            destroy(&bo);
            bo = create(POULSBACK_COLOUR_GPU, 4);
            assert(page_allocs - allocs == 304);
            destroy(&bo);
        }
        unloaded(0, 0);
    }
    assert(!warnings && !problems);
}

/* The top of memory is BSM plus the stolen size, codes 1 to 3 of GMCH bits 6:4 (1, 4 and 8 MiB),
 * or at most 16 MiB above that; a code without a size gives none. */
static void test_stolen_memory(void)
{
    static const u32 sizes[8] = {0, 1, 4, 8}, tops[] = {512, 1024, 2048};

    for (u32 t = 0; t < ARRAY_SIZE(tops); t++)
        for (u32 code = 0; code < 8; code++)
            for (int below = -1; below <= 17; below++) {
                const bool on = sizes[code] && below >= 0 && below <= 16;

                poulsbo(tops[t], 476);
                set_stolen(code, tops[t] - sizes[code] - (u32)below);
                poulsback_colour_init(&drm);
                expect("enabled", "enabled", on);
                expect("enabled", "tom_mib", on ? tops[t] : 0);
                expect("enabled", "lowmem_mib", 476);
                poulsback_colour_fini();
            }
    /* All of RAM counts, not low memory alone, and it must fit the size. */
    poulsbo(1024, 476);
    ram.totalram -= 200UL << 8;
    ram.totalhigh -= 200UL << 8;
    poulsback_colour_init(&drm);
    expect("enabled", "enabled", 0);
    unloaded(0, 0);
}

/* The two boards measured at 1 GiB place by A28, and the parameter pool by A29 as well with more
 * than 512 MiB of low memory; any other identity, and either board at another size, by the bank
 * bit of its size. */
static void test_boards(void)
{
    static const struct {
        const char *vendor, *product, *board;
        bool measured;
    } boards[] = {
        {"Dell Inc.", "Inspiron 1210   ", "0X605H", true},
        {"FUJITSU", "FMVLUC50N", "FJNB1EE", true},
        {"Dell Inc.", "Inspiron 1210", "0X605H", false},
        {"Dell Inc.", "Inspiron 1210   ", "0X605H2", false},
        {"Dell Inc. ", "Inspiron 1210   ", "0X605H", false},
        {"FUJITSU", "FMVLUC50N", "FJNB1EF", false},
        {"FUJITSU", "Inspiron 1210   ", "0X605H", false},
        {"FUJITSU LIMITED", "FMVLUC50N", "FJNB1EE", false},
        {"Dell Inc.", "Inspiron 1210   ", NULL, false},
        {NULL, NULL, NULL, false},
    };
    static const struct {
        u32 installed, low;
        u8 bit, measured_bit, second_bit;
    } sizes[] = {
        {512, 476, 18, 18, 0},
        {1024, 512, 18, 28, 0},
        {1024, 880, 18, 28, 29},
        {2048, 880, 28, 28, 0},
    };

    for (u32 b = 0; b < ARRAY_SIZE(boards); b++)
        for (u32 s = 0; s < ARRAY_SIZE(sizes); s++) {
            const u8 bit = boards[b].measured ? sizes[s].measured_bit : sizes[s].bit;
            const u8 second_bit = boards[b].measured ? sizes[s].second_bit : 0;
            const u64 pfn_bit = 1ULL << (bit - 12), other = second_bit ? A29 : 0;

            firmware(boards[b].vendor, boards[b].product, boards[b].board);
            poulsbo(sizes[s].installed, sizes[s].low);
            poulsback_colour_init(&drm);
            expect("enabled", "primary", bit);
            expect("enabled", "secondary", second_bit);
            expect("class none", "mask", 0);
            expect("class display", "mask", pfn_bit);
            expect("class display", "val", pfn_bit);
            expect("class gpu", "mask", pfn_bit);
            expect("class gpu", "val", 0);
            expect("class dpm", "mask", pfn_bit | other);
            expect("class dpm", "val", other);
            poulsback_colour_fini();
        }
    unloaded(0, 0);
}

/* The cache keeps 64 MiB or a sixteenth of low memory, the WC pool 4096 pages or a 48th; placement
 * needs more than 256 MiB of low memory. */
static void test_limits(void)
{
    static const struct {
        u32 installed, low, cache, pool;
        bool on;
    } limits[] = {
        {2048, 1984, 16384, 4096, true}, {1024, 880, 14080, 4096, true},
        {512, 476, 7616, 2538, true},    {1024, 256, 4096, 1365, false},
        {1024, 0, 0, 0, false},
    };

    for (u32 i = 0; i < ARRAY_SIZE(limits); i++) {
        poulsbo(limits[i].installed, limits[i].low);
        poulsback_colour_init(&drm);
        expect("enabled", "enabled", limits[i].on);
        expect("cache", "max_pages", limits[i].cache);
        expect("wcpool", "bound", limits[i].pool);
        assert(!shrinker(WCPOOL) == !limits[i].pool);
        poulsback_colour_fini();
    }
    unloaded(0, 0);
}

/* Each class gets pages of its colour, never charged when they come from a stashed block, and the
 * file counts where they came from. */
static void test_placement(void)
{
    struct mem_cgroup group;
    struct page **display, **gpu, **pages;
    u32 allocs;

    poulsbo(2048, 880);
    poulsback_colour_init(&drm);
    task.memcg = &group;

    /* The four GPU-coloured blocks ahead of the first display one are kept. */
    display = pages_of(POULSBACK_COLOUR_DISPLAY, 256, BO_GFP);
    expect_colour(display, 256, A28, A28);
    assert(page_allocs == 5 && !display[0]->memcg);
    expect("cache", "pages", 1024);
    expect("cache", "stashed", 1024);
    expect("bucket 0", "pages", 1024);
    expect("bucket 0", "blocks_o8", 4);
    expect("bucket 1", "pages", 0);
    expect("class display", "allocs", 1);
    expect("class display", "pages", 256);
    expect("class display", "rejected_pages", 1024);
    expect("class display", "total_us", 5);

    /* They serve the GPU class: a block cut for ten pages, then its rest and one more block. */
    allocs = page_allocs;
    gpu = pages_of(POULSBACK_COLOUR_GPU, 10, BO_GFP);
    expect_colour(gpu, 10, A28, 0);
    expect("cache", "hits", 10);
    expect("split", "split", 1);
    expect("bucket 0", "pages", 1014);
    expect("bucket 0", "pages_or_runs", 1);
    expect("bucket 0", "blocks_o8", 3);
    poulsback_colour_free_pages(gpu, 10);
    gpu = pages_of(POULSBACK_COLOUR_GPU, 300, BO_GFP);
    expect_colour(gpu, 300, A28, 0);
    assert(page_allocs == allocs);
    poulsback_colour_free_pages(gpu, 300);
    poulsback_colour_free_pages(display, 256);
    expect("cache", "recycled", 566);
    expect("bucket 1", "pages", 256);

    /* One colour keeps 1,024 entries. */
    first_region = last_region = 1;
    display = pages_of(POULSBACK_COLOUR_DISPLAY, 768, GFP_USER);
    first_region = last_region = 3;
    pages = pages_of(POULSBACK_COLOUR_DISPLAY, 260, GFP_USER);
    poulsback_colour_free_pages(display, 768);
    poulsback_colour_free_pages(pages, 260);
    expect("bucket 1", "pages_or_runs", 1024);
    expect("cache", "recycle_released", 4);
    poulsback_colour_fini();
    assert(!used);

    /* 512 MiB places by A18, whose runs hold no order-8 block. */
    poulsbo(512, 476);
    first_region = 0;
    poulsback_colour_init(&drm);
    display = pages_of(POULSBACK_COLOUR_DISPLAY, 16, GFP_USER);
    expect_colour(display, 16, A18, A18);
    expect("bucket 0", "blocks_o4", 4);
    poulsback_colour_free_pages(display, 16);
    poulsback_colour_fini();

    /* Memory of the wrong colour only: the parameter pool gives up A29, the display A28. */
    poulsbo(1024, 880);
    firmware("FUJITSU", "FMVLUC50N", "FJNB1EE");
    last_region = 0;
    poulsback_colour_init(&drm);
    pages = pages_of(POULSBACK_COLOUR_DPM, 3, GFP_KERNEL);
    expect("class dpm", "fb_primary_allocs", 1);
    expect("class dpm", "fb_primary_pages", 3);
    display = pages_of(POULSBACK_COLOUR_DISPLAY, 2, GFP_USER);
    expect("class display", "fb_any_allocs", 1);
    expect("class display", "fb_any_pages", 2);
    poulsback_colour_free_pages(pages, 3);
    poulsback_colour_free_pages(display, 2);
    first_region = 2;
    last_region = 3;
    pages = pages_of(POULSBACK_COLOUR_DPM, 3, GFP_KERNEL);
    expect_colour(pages, 3, A28 | A29, A29);
    poulsback_colour_free_pages(pages, 3);
    assert(!warnings && !problems);
    unloaded(0, 0);
}

/* A kernel that zeroes every allocation needs no second pass, but a recycled page does. The
 * longest search is max_us. */
static void test_zeroing(void)
{
    struct page **pages;

    poulsbo(2048, 880);
    init_on_alloc = true;
    first_region = 1;
    poulsback_colour_init(&drm);
    pages = pages_of(POULSBACK_COLOUR_DISPLAY, 300, GFP_USER); /* an order-8, 2 order-4 and 12 */
    assert(!clears && page_allocs == 15);
    poulsback_colour_free_pages(pages, 300);
    pages = pages_of(POULSBACK_COLOUR_DISPLAY, 301, GFP_USER);
    assert(clears == 300 && page_allocs == 16);
    expect("class display", "total_us", 16);
    expect("class display", "max_us", 15);
    poulsback_colour_free_pages(pages, 301);
    unloaded(0, 0);
}

/* A freed page is kept for its colour, unless it is charged, referenced elsewhere or high. */
static void test_recycling(void)
{
    struct mem_cgroup group;
    struct page **pages, *high, *shared;
    u32 allocs;

    poulsbo(2048, 880);
    first_region = 1;
    poulsback_colour_init(&drm);

    pages = pages_of(POULSBACK_COLOUR_DISPLAY, 4, BO_GFP);
    poulsback_colour_free_pages(pages, 4);
    expect("cache", "recycled", 4);
    assert(used == 4);
    allocs = page_allocs;
    pages = pages_of(POULSBACK_COLOUR_DISPLAY, 4, BO_GFP);
    assert(page_allocs == allocs);

    shared = pages[1];
    shared->refs++;
    poulsback_colour_free_pages(pages, 4);
    expect("cache", "recycled", 7);
    expect("cache", "recycle_charged", 1);
    assert(shared->used && shared->refs == 1 && used == 4);
    __free_page(shared);

    high = alloc_page(GFP_USER | __GFP_HIGHMEM);
    assert(PageHighMem(high));
    poulsback_colour_put_pages(&high, 1);
    assert(!high->used);
    expect("cache", "recycle_charged", 2);

    task.memcg = &group;
    pages = pages_of(POULSBACK_COLOUR_DISPLAY, 8, BO_GFP); /* 3 recycled, 5 charged */
    poulsback_colour_free_pages(pages, 8);
    expect("cache", "recycled", 10);
    expect("cache", "recycle_charged", 7);
    assert(used == 3);
    unloaded(0, 0);
}

/* Counts, SHRINK_EMPTY and SHRINK_STOP, and scans that return what they freed. */
static void test_shrinkers(void)
{
#if ULONG_MAX > UINT32_MAX
    const unsigned long everything = 1UL << 32; /* its low 32 bits are 0 */
#else
    const unsigned long everything = ULONG_MAX;
#endif
    struct page **display, *oldest[3];
    struct bo a, b;

    poulsbo(2048, 880);
    poulsback_colour_init(&drm);
    assert(cached(COLOUR) == SHRINK_EMPTY && scan(COLOUR, 128) == SHRINK_STOP);
    assert(cached(WCPOOL) == SHRINK_EMPTY && scan(WCPOOL, 128) == SHRINK_STOP);

    display = pages_of(POULSBACK_COLOUR_DISPLAY, 256, GFP_USER);
    assert(cached(COLOUR) == 1024 && used == 1280);
    assert(scan(COLOUR, 0) == SHRINK_STOP && used == 1280);
    assert(scan(COLOUR, 1) == 256 && used == 1024); /* a whole block */
    expect("cache", "shrunk", 256);
    assert(scan(COLOUR, everything) == 768 && used == 256);
    assert(cached(COLOUR) == SHRINK_EMPTY && scan(COLOUR, everything) == SHRINK_STOP);

    /* The WC pool frees its oldest pages, WB again, to the page allocator. */
    first_region = 1;
    a = create(POULSBACK_COLOUR_DISPLAY, 4);
    b = create(POULSBACK_COLOUR_DISPLAY, 6);
    memcpy(oldest, a.pages, sizeof(oldest));
    destroy(&a);
    destroy(&b);
    assert(cached(WCPOOL) == 10 && wc_pages == 10);
    assert(scan(WCPOOL, 0) == SHRINK_STOP && cached(WCPOOL) == 10);
    assert(scan(WCPOOL, 3) == 3 && cached(WCPOOL) == 7);
    for (u32 i = 0; i < 3; i++)
        assert(!oldest[i]->used);
    assert(used == 263 && wc_pages == 7);
    assert(scan(WCPOOL, everything) == 7 && cached(WCPOOL) == SHRINK_EMPTY);
    expect("wcpool", "rel_shrink", 10);
    expect("cache", "recycled", 0);
    poulsback_colour_free_pages(display, 256);
    unloaded(0, 0);
}

/* A freed BO's pages stay WC for the next create of their class and memory cgroup, zeroed for it;
 * a page referenced elsewhere takes its BO out of the pool. */
static void test_wc_pages(void)
{
    struct mem_cgroup one, two;
    struct page *shared;
    struct bo a, b;
    u32 calls;

    poulsbo(2048, 880);
    poulsback_colour_init(&drm);
    a = create(POULSBACK_COLOUR_GPU, 8);
    calls = attribute_calls;
    destroy(&a);
    assert(wc_pages == 8 && used == 8);
    a = create(POULSBACK_COLOUR_GPU, 8);
    assert(attribute_calls == calls && calls == 1);
    destroy(&a);
    a = create(POULSBACK_COLOUR_GPU, 12);
    expect("wcpool", "hit_pages", 16);
    expect("wcpool", "miss_pages", 12);
    expect("wcpool", "wc_pages", 12);
    expect("wcpool", "wc_ns", 12 * WC_NS);
    expect("wcpool", "adds", 16);

    /* An allocation or an attribute call that fails takes nothing. */
    destroy(&a);
    b.pages = NULL;
    first_region = 4; /* no memory */
    assert(poulsback_wcpool_alloc(POULSBACK_COLOUR_GPU, 13, BO_GFP, &b.pages) == -ENOMEM);
    first_region = 0;
    array_fail_in = 1;
    assert(poulsback_wcpool_alloc(POULSBACK_COLOUR_GPU, 13, BO_GFP, &b.pages) == -ENOMEM);
    wc_fail_in = 1;
    assert(poulsback_wcpool_alloc(POULSBACK_COLOUR_GPU, 15, BO_GFP, &b.pages) == -ENOMEM);
    assert(!b.pages && wc_pages == 12 && cached(COLOUR) == 3);
    expect("wcpool", "pages", 12);

    /* Charged pages serve their own memory cgroup, and go back to the allocator uncharged. */
    task.memcg = &one;
    poulsback_colour_fini();
    poulsback_colour_init(&drm);
    a = create(POULSBACK_COLOUR_GPU, 5);
    assert(a.pages[4]->memcg == &one);
    destroy(&a);
    task.memcg = &two;
    b = create(POULSBACK_COLOUR_GPU, 5);
    expect("wcpool", "memcg_skip_pages", 5);
    task.memcg = &root;
    a = create(POULSBACK_COLOUR_GPU, 5);
    expect("wcpool", "memcg_skip_pages", 10);
    destroy(&a);
    task.memcg = &one;
    calls = attribute_calls;
    a = create(POULSBACK_COLOUR_GPU, 5);
    assert(attribute_calls == calls && a.pages[0]->memcg == &one);

    shared = a.pages[2];
    shared->refs++;
    destroy(&a);
    assert(attribute_calls == calls + 1 && shared->used && shared->refs == 1 && !shared->wc);
    expect("wcpool", "pages", 5);
    expect("cache", "recycle_charged", 5);
    __free_page(shared);
    destroy(&b);
    expect("wcpool", "adds", 43);
    b = create(POULSBACK_COLOUR_DISPLAY, 2);
    expect("wcpool", "pages", 10);
    expect("class display", "allocs", 1);
    destroy(&b);
    assert(!warnings && !problems);
    unloaded(0, 0);
}

/* Past its bound the pool gives its oldest pages to the colour cache. */
static void test_bound(void)
{
    struct page *oldest, *next;
    struct bo a, b;

    poulsbo(1024, 257);
    poulsback_colour_init(&drm);
    expect("wcpool", "bound", 1370);
    a = create(POULSBACK_COLOUR_GPU, 900);
    b = create(POULSBACK_COLOUR_GPU, 500);
    oldest = a.pages[29];
    next = a.pages[30];
    destroy(&a);
    expect("wcpool", "rel_evict", 0);
    destroy(&b);
    expect("wcpool", "rel_evict", 30);
    assert(!oldest->wc && next->wc);
    expect("wcpool", "pages", 1370);
    expect("cache", "recycled", 30);
    unloaded(0, 0);
}

/* Every second while pages are pooled the work gives those two seconds old to the colour cache. */
static void test_age(void)
{
    struct bo a, b;

    poulsbo(2048, 880);
    poulsback_colour_init(&drm);
    a = create(POULSBACK_COLOUR_GPU, 4);
    b = create(POULSBACK_COLOUR_GPU, 3);
    assert(!armed);
    destroy(&a);
    assert(armed && armed->due_ns == clock_ns + SEC);
    second();
    expect("wcpool", "pages", 4);
    destroy(&b);
    second();
    expect("wcpool", "pages", 3);
    expect("wcpool", "rel_age", 4);
    expect("wcpool", "wb_pages", 4);
    expect("wcpool", "wb_ns", 4 * WB_NS);
    expect("cache", "recycled", 4);
    assert(wc_pages == 3 && armed);
    second();
    expect("wcpool", "pages", 0);
    assert(!wc_pages && !armed && used == 7);
    unloaded(0, 0);
}

/* Reclaim enters the shrinkers from every allocation of the pools: it finds no lock it would wait
 * for, and skips the WC pool while a batch is released. */
static void test_reclaim(void)
{
    struct page **display;
    struct bo a, b;

    poulsbo(2048, 880);
    pressure = true;
    poulsback_colour_init(&drm);
    a = create(POULSBACK_COLOUR_GPU, 4);
    b = create(POULSBACK_COLOUR_GPU, 6);
    destroy(&a);
    second();
    destroy(&b);
    assert(!scans_stopped);
    second(); /* restores a's pages, with b's in the pool */
    assert(scans_stopped == 1);
    expect("wcpool", "rel_age", 4);
    expect("wcpool", "pages", 6);
    display = pages_of(POULSBACK_COLOUR_DISPLAY, 256, BO_GFP);
    expect("wcpool", "rel_shrink", 6);
    a = create(POULSBACK_COLOUR_GPU, 4);
    destroy(&a);
    poulsback_colour_free_pages(display, 256);
    poulsback_colour_init(&drm);
    unloaded(0, 0);
}

/* Without memory for its ring the WC pool stays off and BOs take the WB path; without a shrinker
 * the pages wait for their age, the colour cache's for the unload. */
static void test_init_failures(void)
{
    struct page **display;
    struct bo bo;

    poulsbo(2048, 880);
    for (u32 i = 1; i <= 2; i++) {
        array_fail_in = i;
        poulsback_colour_init(&drm);
        assert(problems == i && !arrays && !shrinker(WCPOOL) && shrinker(COLOUR));
        expect("wcpool", "bound", 0);
        bo = create(POULSBACK_COLOUR_GPU, 3);
        destroy(&bo);
        assert(!wc_pages && !armed);
        expect("cache", "recycled", 3);
        poulsback_colour_fini();
        assert(!used && !arrays);
    }
    shrinker_fail_in = 1;
    poulsback_colour_init(&drm);
    assert(problems == 3 && !shrinker(WCPOOL) && shrinker(COLOUR));
    bo = create(POULSBACK_COLOUR_GPU, 3);
    destroy(&bo);
    second();
    assert(wc_pages == 3);
    second();
    assert(!wc_pages);
    poulsback_colour_fini();

    shrinker_fail_in = 2;
    poulsback_colour_init(&drm);
    assert(problems == 4 && shrinker(WCPOOL) && !shrinker(COLOUR));
    display = pages_of(POULSBACK_COLOUR_DISPLAY, 256, GFP_USER);
    poulsback_colour_free_pages(display, 256);
    expect("cache", "pages", 1280);
    unloaded(0, 0);
}

/* A second init starts from the machine it finds; a BO of the first one lives on. */
static void test_second_init(void)
{
    struct page **display;
    struct bo a, b;

    poulsbo(2048, 880);
    poulsback_colour_init(&drm);
    display = pages_of(POULSBACK_COLOUR_DISPLAY, 256, GFP_USER);
    a = create(POULSBACK_COLOUR_GPU, 4);
    b = create(POULSBACK_COLOUR_GPU, 5);
    destroy(&a);
    poulsbo(512, 476);
    poulsback_colour_init(&drm);
    assert(used == 256 + 5 && wc_pages == 5 && arrays == 2 + 2 && !armed);
    assert(shrinker(COLOUR) && shrinker(WCPOOL));
    expect("enabled", "primary", 18);
    expect("cache", "pages", 0);
    expect("cache", "stashed", 0);
    expect("wcpool", "pages", 0);
    expect("wcpool", "bound", 2538);
    expect("wcpool", "rel_teardown", 4);
    destroy(&b);
    expect("wcpool", "pages", 5);
    poulsback_colour_free_pages(display, 256);
    unloaded(0, 0);
}

/* Another thread frees a BO at each wait of a teardown: the pool takes none of them. Its own pages
 * are there for the scan and the work that still run. */
static struct bo racing[2];
static void teardown_race(const char *wait)
{
    if (!strcmp(wait, WCPOOL)) {
        assert(cached(WCPOOL) == 9);
        destroy(&racing[0]);
        assert(cached(WCPOOL) == 9 && scan(WCPOOL, 1) == 1);
    } else if (!strcmp(wait, "age work")) {
        assert(!shrinker(WCPOOL) && shrinker(COLOUR));
        assert(wc_pages == 5 + 3 + 2 && !armed); /* pooled, and of living BOs */
        destroy(&racing[1]);
        assert(wc_pages == 5 + 2 && !armed);
    } else {
        assert(!strcmp(wait, COLOUR) && wc_pages == 2 && arrays == 1);
        assert(cached(COLOUR) == 7 + 3 + 3 + 5); /* the BOs', the work's and the teardown's */
    }
}

static void test_teardown(void)
{
    struct poulsback_wcpool_stats st;
    struct bo old, young, late;

    poulsbo(2048, 880);
    poulsback_colour_init(&drm);
    old = create(POULSBACK_COLOUR_GPU, 4);
    young = create(POULSBACK_COLOUR_GPU, 5);
    racing[0] = create(POULSBACK_COLOUR_GPU, 7);
    racing[1] = create(POULSBACK_COLOUR_GPU, 3);
    late = create(POULSBACK_COLOUR_GPU, 2);
    destroy(&old);
    clock_ns += 2 * SEC; /* the work is due */
    destroy(&young);
    teardown_hook = teardown_race;
    poulsback_colour_fini();
    teardown_hook = NULL;
    poulsback_wcpool_stats(&st);
    assert(st.adds == 9 && st.rel_shrink == 1 && st.rel_age == 3 && st.rel_teardown == 5);
    assert(!st.pages && !st.bound && used == 2);

    destroy(&late);
    assert(!used && !armed && !warnings);
    poulsback_colour_fini();
    unloaded(0, 0);
}

/* A BO whose WB restore fails keeps its pages, and the pool takes none after that. */
static void test_failed_restore(void)
{
    struct bo a, b, c, d;

    poulsbo(2048, 880);
    poulsback_colour_init(&drm);
    a = create(POULSBACK_COLOUR_GPU, 4);
    b = create(POULSBACK_COLOUR_GPU, 3);
    c = create(POULSBACK_COLOUR_GPU, 5);
    d = create(POULSBACK_COLOUR_GPU, 6);

    /* A BO past the pool (a page is referenced elsewhere) that cannot be freed keeps its array
     * too; its module reference is the caller's. */
    wb_fail_in = 1;
    b.pages[0]->refs++;
    assert(poulsback_wcpool_free(b.cls, b.pages, b.count) == -ENOMEM);
    b.pages[0]->refs--;
    assert(!mock_module.refs);
    expect("wcpool", "restore_fail", 3);
    destroy(&c); /* the pool has ended */
    expect("wcpool", "adds", 0);
    unloaded(3 + 4 + 6, 3);
    destroy(&a);
    destroy(&d);
    assert(used == 3 && arrays == 1);
}

/* Pages the pool fails to restore stay held. No BO holds them any more, so the first failure takes
 * a module reference. */
static void test_failed_release(void)
{
    struct page **none = NULL;
    struct bo a, b;

    poulsbo(2048, 880);
    poulsback_colour_init(&drm);
    a = create(POULSBACK_COLOUR_GPU, 6);
    b = create(POULSBACK_COLOUR_GPU, 5);
    destroy(&a);
    wb_fail_in = 1;
    assert(scan(WCPOOL, 2) == SHRINK_STOP);
    assert(mock_module.refs == 1 && problems == 1);
    expect("wcpool", "restore_fail", 2);
    expect("wcpool", "rel_shrink", 0);
    expect("wcpool", "pages", 4);
    destroy(&b);
    expect("wcpool", "pages", 4);

    /* A create that fails holds its two new pages; the four it took are freed. */
    wc_fail_in = wb_fail_in = 1;
    assert(poulsback_wcpool_alloc(POULSBACK_COLOUR_GPU, 6, BO_GFP, &none) == -EIO);
    assert(!none && mock_module.refs == 1 && problems == 2);
    expect("wcpool", "restore_fail", 4);
    expect("wcpool", "pages", 0);

    poulsback_colour_init(&drm);
    a = create(POULSBACK_COLOUR_GPU, 3);
    destroy(&a);
    expect("wcpool", "pages", 0);
    unloaded(4, 0);
}

/* The file is there only with a debugfs directory, and each number has a name of its own. */
static void test_debugfs(void)
{
    struct drm_device no_minor = {.dev = &vga.dev}, no_root = {.primary = &(struct drm_minor){0}};
    const struct file_operations *fops = placement_fops;
    struct inode inode = {0};
    struct file file = {0};
    char *row, *rows, *word, *words;

    placement_fops = NULL;
    poulsback_colour_debugfs_init(NULL);
    poulsback_colour_debugfs_init(&no_minor);
    poulsback_colour_debugfs_init(&no_root);
    assert(!placement_fops);
    placement_fops = fops;
    open_fails = true;
    assert(fops->open(&inode, &file) == -ENOMEM);
    open_fails = false;

    poulsbo(2048, 880);
    poulsback_colour_init(&drm);
    placement();
    for (row = strtok_r(text, "\n", &rows); row; row = strtok_r(NULL, "\n", &rows)) {
        const char *keys[32], *name = NULL;
        u32 n = 0;

        for (word = strtok_r(row, " ", &words); word; word = strtok_r(NULL, " ", &words)) {
            if (*word >= 'a') {
                name = word;
                continue;
            }
            assert(name && n < ARRAY_SIZE(keys));
            for (u32 i = 0; i < n; i++)
                assert(strcmp(keys[i], name));
            keys[n++] = name;
            name = NULL;
        }
        assert(!name);
    }
    unloaded(0, 0);
}

int main(void)
{
    static void (*const tests[])(void) = {
        test_before_init,    test_bridge,         test_stolen_memory, test_boards,
        test_limits,         test_placement,      test_zeroing,       test_recycling,
        test_shrinkers,      test_wc_pages,       test_bound,         test_age,
        test_reclaim,        test_init_failures,  test_second_init,   test_teardown,
        test_failed_restore, test_failed_release, test_debugfs,
    };

    /* The pools are the module's own, and a failed restore ends the WC pool for the boot. */
    for (u32 i = 0; i < ARRAY_SIZE(tests); i++) {
        const pid_t child = fork();
        int status;

        assert(child >= 0);
        if (!child) {
            poulsback_colour_debugfs_init(&drm);
            tests[i]();
            exit(0);
        }
        assert(waitpid(child, &status, 0) == child);
        if (status)
            fprintf(stderr, "test %u failed\n", i);
        assert(!status);
    }
    puts("page pools: all tests passed");
    return 0;
}

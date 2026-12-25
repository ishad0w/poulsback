// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The kernel halves of the page pools (kernel/memory/poulsback_colour.c and poulsback_wcpool.c)
 * linked together over a model of the kernel they call (pool-mocks): the page allocator and the
 * pages' attributes, charges and contents, reclaim, the work queue, debugfs, and the machine that
 * decides the placement. The model aborts where the kernel would break: a sleep, an allocation, an
 * attribute call or a free under a spinlock or in an RCU section, a lock taken twice, a page freed
 * twice, while WC or in another order than allocated. The pools' own logic is the `colour` and
 * `wcpool` suites'. CPU evidence only. */
#include <assert.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include "poulsback_wcpool.h"
#include "pool_kernel_mocks.h"

/* --- The model --- */

#define SEC 1000000000ULL
#define ALLOC_NS 1000U /* a page allocator call */
#define WC_NS 500U     /* a page of set_pages_array_wc */
#define WB_NS 300U
#define JUNK 0xA5

static u64 clock_ns;
static unsigned int spins, mutexes, rcu; /* held */
static bool unflushed;                   /* writes to a WC page since the last wmb() */
static unsigned int problems, warnings;  /* logged; WARN_ON_ONCE */
struct module mock_module;

/* An allocation fails when its countdown ends. */
static unsigned int page_fail_in, array_fail_in, shrinker_fail_in, wc_fail_in, wb_fail_in;
static bool ends(unsigned int *countdown)
{
    return *countdown && !--*countdown;
}

void mock_log(bool problem, const char *format, ...)
{
    (void)format;
    problems += problem;
}

bool mock_warn_on(bool condition)
{
    warnings += condition;
    return condition;
}

void __module_get(struct module *module)
{
    module->refs++;
}

static void sleeps(void)
{
    assert(!spins && !rcu);
}

void spin_lock(spinlock_t *lock)
{
    assert(!lock->held);
    lock->held = true;
    spins++;
}

void spin_unlock(spinlock_t *lock)
{
    assert(lock->held);
    lock->held = false;
    spins--;
}

int mutex_trylock(struct mutex *lock)
{
    if (lock->held)
        return 0;
    lock->held = true;
    mutexes++;
    return 1;
}

/* One thread: nobody would release a held one. */
void mutex_lock(struct mutex *lock)
{
    sleeps();
    assert(mutex_trylock(lock));
}

void mutex_unlock(struct mutex *lock)
{
    assert(lock->held);
    lock->held = false;
    mutexes--;
}

void rcu_read_lock(void)
{
    rcu++;
}

void rcu_read_unlock(void)
{
    assert(rcu--);
}

void wmb(void)
{
    unflushed = false;
}

u64 ktime_get_ns(void)
{
    return clock_ns;
}

/* Another thread at each wait of a teardown: WAIT names the shrinker or the work waited for. */
static void (*teardown_hook)(const char *wait);

static struct delayed_work *armed;
bool schedule_delayed_work(struct delayed_work *work, unsigned long delay)
{
    if (work->pending || work->cancelling)
        return false;
    work->pending = true;
    work->due_ns = clock_ns + delay * (SEC / HZ);
    armed = work;
    return true;
}

static void run_work(void)
{
    struct delayed_work *work = armed;

    armed = NULL;
    work->pending = false;
    work->work.func(&work->work);
}

/* Waits for a running item; one that is due runs just ahead of the cancel. */
bool cancel_delayed_work_sync(struct delayed_work *work)
{
    const bool pending = work->pending;

    sleeps();
    assert(!mutexes); /* the work's */
    work->cancelling = true;
    if (pending && work->due_ns <= clock_ns)
        run_work();
    work->pending = work->cancelling = false;
    armed = NULL;
    if (teardown_hook)
        teardown_hook("age work");
    return pending;
}

static void second(void)
{
    clock_ns += SEC;
    if (armed && armed->due_ns <= clock_ns)
        run_work();
}

/* Shrinkers. Under pressure each allocation reclaims, but not from within reclaim. */
static struct shrinker *shrinkers[2];
static bool pressure;
static unsigned int scans_stopped;

struct shrinker *
poulsback_shrinker(const char *name,
                   unsigned long (*count)(struct shrinker *s, struct shrink_control *sc),
                   unsigned long (*scan)(struct shrinker *s, struct shrink_control *sc))
{
    struct shrinker **slot = shrinkers[0] ? &shrinkers[1] : &shrinkers[0];

    sleeps();
    assert(!*slot);
    if (ends(&shrinker_fail_in))
        return NULL;
    *slot = malloc(sizeof(**slot));
    assert(*slot);
    **slot = (struct shrinker){name, count, scan};
    return *slot;
}

/* Waits for the scans that run. */
void shrinker_free(struct shrinker *s)
{
    sleeps();
    if (!s)
        return;
    if (teardown_hook)
        teardown_hook(s->name);
    assert(s == shrinkers[0] || s == shrinkers[1]);
    shrinkers[s == shrinkers[1]] = NULL;
    free(s);
}

static struct shrinker *shrinker(const char *name)
{
    for (u32 i = 0; i < ARRAY_SIZE(shrinkers); i++)
        if (shrinkers[i] && !strcmp(shrinkers[i]->name, name))
            return shrinkers[i];
    return NULL;
}

static unsigned long cached(const char *name)
{
    struct shrink_control sc = {0};

    return shrinker(name)->count_objects(shrinker(name), &sc);
}

static unsigned long scan(const char *name, unsigned long pages)
{
    struct shrink_control sc = {.nr_to_scan = pages};

    return shrinker(name)->scan_objects(shrinker(name), &sc);
}

static void allocation_sleeps(void)
{
    static bool reclaiming;

    sleeps();
    if (!pressure || reclaiming)
        return;
    reclaiming = true;
    for (u32 i = 0; i < ARRAY_SIZE(shrinkers); i++)
        if (shrinkers[i] && cached(shrinkers[i]->name) != SHRINK_EMPTY)
            scans_stopped += scan(shrinkers[i]->name, 128) == SHRINK_STOP;
    reclaiming = false;
}

/* Pages: 1024 at each value of A29:A28, then some high memory. */
#define REGION 1024U
#define LOW_PAGES (4U * REGION)
#define HIGH_PAGES 16U
#define A18 (1ULL << 6) /* in a PFN */
#define A28 (1ULL << 16)
#define A29 (1ULL << 17)
static struct page map[LOW_PAGES + HIGH_PAGES];
static u8 contents[LOW_PAGES][PAGE_SIZE] __attribute__((aligned(4096)));
static const u8 zeroes[PAGE_SIZE];
/* Allocations take the lowest free block of regions FIRST to LAST. */
static u32 first_region, last_region = 3;
static bool init_on_alloc;
static u32 used, wc_pages; /* pages */
static u32 page_allocs, attribute_calls, clears;
static struct mem_cgroup root;
static struct task_struct task = {.memcg = &root};
struct task_struct *current = &task;

static u32 index_of(const struct page *page)
{
    assert(page >= map && page < map + ARRAY_SIZE(map));
    return (u32)(page - map);
}

unsigned long page_to_pfn(const struct page *page)
{
    const u32 i = index_of(page);

    return ((unsigned long)(i / REGION) << 16) + 0x4000U + i % REGION;
}

bool PageHighMem(const struct page *page)
{
    return index_of(page) >= LOW_PAGES;
}

/* High memory has none. */
void *page_address(const struct page *page)
{
    return PageHighMem(page) ? NULL : contents[index_of(page)];
}

void clear_page(void *address)
{
    const size_t i = (size_t)((u8(*)[PAGE_SIZE])address - contents);

    assert(!spins && i < LOW_PAGES && map[i].used);
    unflushed |= map[i].wc;
    memset(contents[i], 0, PAGE_SIZE);
    clears++;
}

bool want_init_on_alloc(gfp_t gfp)
{
    return init_on_alloc || (gfp & __GFP_ZERO);
}

struct page *alloc_pages(gfp_t gfp, unsigned int order)
{
    const bool high = gfp & __GFP_HIGHMEM;
    const u32 end = high ? ARRAY_SIZE(map) : (last_region + 1) * REGION, size = 1U << order;
    u32 i, n;

    allocation_sleeps();
    clock_ns += ALLOC_NS;
    page_allocs++;
    if (ends(&page_fail_in))
        return NULL;
    for (i = high ? LOW_PAGES : first_region * REGION; i + size <= end; i += size) {
        for (n = 0; n < size && !map[i + n].used; n++)
            ;
        if (n < size)
            continue;
        for (n = 0; n < size; n++)
            map[i + n].used = true;
        map[i].order = (u8)order;
        map[i].refs = 1;
        if ((gfp & __GFP_ACCOUNT) && current->memcg != &root)
            map[i].memcg = current->memcg;
        if (!high)
            memset(contents[i], want_init_on_alloc(gfp) ? 0 : JUNK, size * PAGE_SIZE);
        used += size;
        return &map[i];
    }
    return NULL;
}

void __free_pages(struct page *page, unsigned int order)
{
    assert(!spins && page->used && page->refs > 0 && page->order == order);
    if (--page->refs)
        return;
    for (u32 n = 0; n < 1U << order; n++) {
        assert(page[n].used && !page[n].refs && !page[n].wc);
        page[n] = (struct page){0};
        used--;
    }
}

void split_page(struct page *page, unsigned int order)
{
    assert(page->used && page->refs == 1 && page->order == order);
    for (u32 n = 0; n < 1U << order; n++) {
        page[n].order = 0;
        page[n].refs = 1;
        page[n].memcg = page->memcg;
    }
}

struct mem_cgroup *folio_memcg(struct folio *folio)
{
    assert(rcu);
    return folio->page.memcg;
}

struct mem_cgroup *mem_cgroup_from_task(struct task_struct *of)
{
    assert(rcu);
    return of->memcg;
}

/* Allocates to split large mappings. A failure leaves half of the pages changed. */
static int set_attribute(struct page **pages, int count, bool wc, unsigned int *fail_in)
{
    const bool fail = ends(fail_in);

    allocation_sleeps();
    attribute_calls++;
    clock_ns += (u64)count * (wc ? WC_NS : WB_NS);
    for (int i = 0; i < count; i++) {
        assert(pages[i]->used && pages[i]->refs > 0 && !PageHighMem(pages[i]));
        assert(!wc || !pages[i]->wc);
        if (fail && i >= count / 2)
            continue;
        wc_pages += (u32)wc - (u32)pages[i]->wc;
        pages[i]->wc = wc;
    }
    return fail ? -ENOMEM : 0;
}

int set_pages_array_wc(struct page **pages, int count)
{
    return set_attribute(pages, count, true, &wc_fail_in);
}

int set_pages_array_wb(struct page **pages, int count)
{
    return set_attribute(pages, count, false, &wb_fail_in);
}

/* Arrays, with their size and a mark ahead of them. */
#define LIVE 0x6c697665ULL
static unsigned int arrays;
void *kvmalloc_array(size_t n, size_t size, gfp_t gfp)
{
    u64 *a;

    (void)gfp;
    allocation_sleeps();
    if (ends(&array_fail_in))
        return NULL;
    assert(n && size);
    a = malloc(2 * sizeof(*a) + n * size);
    assert(a);
    a[0] = LIVE;
    memset(a + 2, JUNK, n * size);
    arrays++;
    return a + 2;
}

void kvfree(const void *address)
{
    u64 *a = (u64 *)address;

    sleeps();
    if (!a)
        return;
    a -= 2;
    assert(a[0] == LIVE);
    a[0] = 0;
    arrays--;
    free(a);
}

/* The machine. */
static struct pci_bus bus;
static struct pci_dev bridge = {.bus = &bus}, vga = {.bus = &bus, .devfn = PCI_DEVFN(2, 0)};
static bool bridge_absent;
static unsigned int bridge_refs;
static u8 config[256]; /* the graphics function's */
static struct sysinfo ram;
static const char *identity[DMI_STRING_MAX];

struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int number, unsigned int devfn)
{
    if (bridge_absent || domain != bus.domain || number != bus.number || devfn != bridge.devfn)
        return NULL;
    bridge_refs++;
    return &bridge;
}

void pci_dev_put(struct pci_dev *dev)
{
    assert(dev == &bridge && bridge_refs--);
}

int pci_read_config_word(const struct pci_dev *dev, int where, u16 *value)
{
    assert(dev == &vga && !(where & 1));
    memcpy(value, config + where, sizeof(*value));
    return 0;
}

int pci_read_config_dword(const struct pci_dev *dev, int where, u32 *value)
{
    assert(dev == &vga && !(where & 3));
    memcpy(value, config + where, sizeof(*value));
    return 0;
}

void si_meminfo(struct sysinfo *info)
{
    *info = ram;
}

const struct dmi_system_id *dmi_first_match(const struct dmi_system_id *list)
{
    for (; list->matches[0].slot != DMI_NONE; list++) {
        u32 i;

        for (i = 0; i < ARRAY_SIZE(list->matches) && list->matches[i].slot != DMI_NONE; i++) {
            const struct dmi_strmatch *m = &list->matches[i];
            const char *is = identity[m->slot];

            if (!is || (m->exact_match ? strcmp(is, m->substr) != 0 : !strstr(is, m->substr)))
                break;
        }
        if (i == ARRAY_SIZE(list->matches) || list->matches[i].slot == DMI_NONE)
            return list;
    }
    return NULL;
}

/* debugfs: the one file and its readers. */
static struct dentry debugfs_root;
static struct drm_minor minor = {.debugfs_root = &debugfs_root};
static struct drm_device drm = {.dev = &vga.dev, .primary = &minor};
static const struct file_operations *placement_fops;
static unsigned int readers;
static bool open_fails;

struct dentry *debugfs_create_file(const char *name, umode_t mode, struct dentry *parent,
                                   void *data, const struct file_operations *fops)
{
    static struct dentry file;

    (void)data;
    assert(!strcmp(name, "poulsback_placement") && mode == 0444 && parent == &debugfs_root);
    assert(!placement_fops && fops->owner == THIS_MODULE);
    placement_fops = fops;
    return &file;
}

int single_open(struct file *file, int (*show)(struct seq_file *m, void *unused), void *data)
{
    struct seq_file *m = open_fails ? NULL : calloc(1, sizeof(*m));

    if (!m)
        return -ENOMEM;
    m->show = show;
    m->private = data;
    file->private_data = m;
    readers++;
    return 0;
}

int single_release(struct inode *inode, struct file *file)
{
    (void)inode;
    free(file->private_data);
    readers--;
    return 0;
}

ssize_t seq_read(struct file *file, char *to, size_t size, loff_t *at)
{
    struct seq_file *m = file->private_data;

    assert(!*at && !m->show(m, NULL) && m->count < size);
    memcpy(to, m->text, m->count + 1);
    return (ssize_t)m->count;
}

loff_t seq_lseek(struct file *file, loff_t offset, int whence)
{
    (void)file, (void)whence;
    return offset;
}

void seq_printf(struct seq_file *m, const char *format, ...)
{
    va_list args;

    va_start(args, format);
    m->count += (size_t)vsnprintf(m->text + m->count, sizeof(m->text) - m->count, format, args);
    va_end(args);
    assert(m->count < sizeof(m->text));
}

/* --- What the tests share --- */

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

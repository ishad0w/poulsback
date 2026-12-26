// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* The model behind pool_kernel_mocks.h: the page allocator and the pages' attributes, charges and
 * contents, reclaim, the work queue, debugfs, and the machine that decides the placement. It aborts
 * where the kernel would break: a sleep, an allocation, an attribute call or a free under a spinlock
 * or in an RCU section, a lock taken twice, a page freed twice, while WC or in another order than
 * allocated. One test file of a suite includes it. */
#ifndef POOL_MODEL_H
#define POOL_MODEL_H

#include <assert.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "pool_kernel_mocks.h"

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
    assert(lock->ready && !lock->held);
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

/* For the suite that runs the work. */
__attribute__((unused)) static void second(void)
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

    assert(gfp);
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

    assert(gfp);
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

#endif

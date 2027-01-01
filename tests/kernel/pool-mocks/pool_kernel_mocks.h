// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

/* CPU stand-ins for the kernel calls of poulsback_colour.c and poulsback_wcpool.c in the `colour`,
 * `wcpool` and `page-pools` host suites. The last links both files as objects of their own: what
 * keeps state is declared here and defined once, by the model (pool_model.h). */
#ifndef POOL_KERNEL_MOCKS_H
#define POOL_KERNEL_MOCKS_H

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef unsigned long long u64; /* the kernel's: printed as %llu */
typedef unsigned int gfp_t;
/* Not the pools': ARM64's <signal.h> takes them from <linux/types.h>, here a stand-in. */
typedef uint8_t __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef unsigned long long __u64;
typedef unsigned short umode_t;

#define U32_MAX UINT32_MAX
#define PAGE_SHIFT 12
#define PAGE_SIZE (1UL << PAGE_SHIFT)
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define min_t(type, a, b) min((type)(a), (type)(b))
#define container_of(ptr, type, member) ((type *)(void *)((char *)(ptr) - offsetof(type, member)))
static inline u64 div_u64(u64 dividend, u32 divisor)
{
    return dividend / divisor;
}

/* The log: warnings and errors are counted. */
__attribute__((format(printf, 2, 3))) void mock_log(bool problem, const char *format, ...);
bool mock_warn_on(bool condition);
#define pr_err(...) mock_log(true, __VA_ARGS__)
#define pr_warn(...) mock_log(true, __VA_ARGS__)
#define drm_warn(dev, ...) ((void)(dev), mock_log(true, __VA_ARGS__))
#define drm_info(dev, ...) ((void)(dev), mock_log(false, __VA_ARGS__))
#define WARN_ON_ONCE(condition) mock_warn_on(condition)

struct module {
    unsigned int refs;
};
extern struct module mock_module;
#define THIS_MODULE (&mock_module)
void __module_get(struct module *module);

/* Locks. */
typedef struct {
    bool ready, held; /* ready: initialized */
} spinlock_t;
#define __SPIN_LOCK_UNLOCKED(name) {.ready = true}
#define spin_lock_init(lock) ((void)(*(lock) = (spinlock_t){.ready = true}))
void spin_lock(spinlock_t *lock);
void spin_unlock(spinlock_t *lock);
struct mutex {
    bool held;
};
#define __MUTEX_INITIALIZER(name) {.held = false}
void mutex_lock(struct mutex *lock);
int mutex_trylock(struct mutex *lock);
void mutex_unlock(struct mutex *lock);
void rcu_read_lock(void);
void rcu_read_unlock(void);
void wmb(void);

/* Time and work. */
#define HZ 250
u64 ktime_get_ns(void);
struct work_struct {
    void (*func)(struct work_struct *work);
};
struct delayed_work {
    struct work_struct work;
    bool pending, cancelling;
    u64 due_ns;
};
#define __DELAYED_WORK_INITIALIZER(name, function, flags)                                          \
    {                                                                                              \
        .work = {.func = (function)}                                                               \
    }
bool schedule_delayed_work(struct delayed_work *work, unsigned long delay);
bool cancel_delayed_work_sync(struct delayed_work *work);

/* Pages, their attributes and the memory cgroups they are charged to. */
#define __GFP_HIGHMEM 0x2U
#define __GFP_DMA32 0x4U
#define __GFP_ZERO 0x100U
#define __GFP_DIRECT_RECLAIM 0x400U
#define __GFP_KSWAPD_RECLAIM 0x800U
#define __GFP_NOWARN 0x2000U
#define __GFP_NORETRY 0x10000U
#define __GFP_ACCOUNT 0x400000U
#define GFP_KERNEL (__GFP_DIRECT_RECLAIM | __GFP_KSWAPD_RECLAIM)
#define GFP_USER GFP_KERNEL
struct mem_cgroup {
    int unused;
};
struct task_struct {
    struct mem_cgroup *memcg;
};
extern struct task_struct *current;
struct page {
    bool used, wc;
    u8 order;                 /* of the block this page heads */
    int refs;                 /* 0 in an unsplit block's other pages */
    struct mem_cgroup *memcg; /* charged, or NULL */
};
struct folio {
    struct page page;
};
#define page_folio(p) ((struct folio *)(p)) /* no compound pages here */
struct page *alloc_pages(gfp_t gfp, unsigned int order);
void __free_pages(struct page *page, unsigned int order);
#define alloc_page(gfp) alloc_pages(gfp, 0)
#define __free_page(page) __free_pages(page, 0)
void split_page(struct page *page, unsigned int order);
unsigned long page_to_pfn(const struct page *page);
void *page_address(const struct page *page);
void clear_page(void *address);
bool PageHighMem(const struct page *page);
bool want_init_on_alloc(gfp_t gfp);
static inline int page_ref_count(const struct page *page)
{
    return page->refs;
}
static inline bool PageMemcgKmem(const struct page *page)
{
    return page->memcg != NULL;
}
struct mem_cgroup *folio_memcg(struct folio *folio);
#define CONFIG_MEMCG 1
struct mem_cgroup *mem_cgroup_from_task(struct task_struct *task);
int set_pages_array_wc(struct page **pages, int count);
int set_pages_array_wb(struct page **pages, int count);
static inline int poulsback_set_pages(struct page **pages, int count,
                                      int (*set)(struct page **pages, int count))
{
    return set(pages, count);
}
void *kvmalloc_array(size_t n, size_t size, gfp_t gfp);
void kvfree(const void *address);
struct sysinfo {
    unsigned long totalram, totalhigh; /* pages */
};
void si_meminfo(struct sysinfo *info);

struct shrink_control {
    unsigned long nr_to_scan;
};
#define SHRINK_STOP (~0UL)
#define SHRINK_EMPTY (~0UL - 1)
struct shrinker {
    const char *name;
    unsigned long (*count_objects)(struct shrinker *s, struct shrink_control *sc);
    unsigned long (*scan_objects)(struct shrinker *s, struct shrink_control *sc);
};
struct shrinker *
poulsback_shrinker(const char *name,
                   unsigned long (*count)(struct shrinker *s, struct shrink_control *sc),
                   unsigned long (*scan)(struct shrinker *s, struct shrink_control *sc));
void shrinker_free(struct shrinker *s);

/* The machine: the PCI bridge, the graphics function and the firmware's identity. */
struct device {
    int unused;
};
struct pci_bus {
    int domain;
    unsigned char number;
};
struct pci_dev {
    struct pci_bus *bus;
    unsigned int devfn;
    u16 vendor, device;
    struct device dev;
};
#define to_pci_dev(d) container_of(d, struct pci_dev, dev)
#define PCI_DEVFN(slot, func) ((((slot) & 0x1fU) << 3) | ((func) & 7U))
#define pci_domain_nr(bus) ((bus)->domain)
struct pci_dev *pci_get_domain_bus_and_slot(int domain, unsigned int bus, unsigned int devfn);
void pci_dev_put(struct pci_dev *dev);
int pci_read_config_word(const struct pci_dev *dev, int where, u16 *value);
int pci_read_config_dword(const struct pci_dev *dev, int where, u32 *value);
enum dmi_field { DMI_NONE, DMI_SYS_VENDOR, DMI_PRODUCT_NAME, DMI_BOARD_NAME, DMI_STRING_MAX };
struct dmi_strmatch {
    unsigned char slot : 7;
    unsigned char exact_match : 1;
    char substr[79];
};
struct dmi_system_id {
    struct dmi_strmatch matches[4];
};
#define DMI_EXACT_MATCH(a, b) {.slot = (a), .substr = b, .exact_match = 1}
const struct dmi_system_id *dmi_first_match(const struct dmi_system_id *list);

/* The DRM device and its debugfs file. */
struct dentry {
    int unused;
};
struct drm_minor {
    struct dentry *debugfs_root;
};
struct drm_device {
    struct device *dev;
    struct drm_minor *primary;
};
struct inode {
    void *i_private;
};
struct file {
    void *private_data;
};
struct file_operations {
    struct module *owner;
    int (*open)(struct inode *inode, struct file *file);
    ssize_t (*read)(struct file *file, char *to, size_t size, loff_t *at);
    loff_t (*llseek)(struct file *file, loff_t offset, int whence);
    int (*release)(struct inode *inode, struct file *file);
};
struct seq_file {
    int (*show)(struct seq_file *m, void *unused);
    void *private;
    size_t count;
    char text[8192];
};
int single_open(struct file *file, int (*show)(struct seq_file *m, void *unused), void *data);
int single_release(struct inode *inode, struct file *file);
ssize_t seq_read(struct file *file, char *to, size_t size, loff_t *at);
loff_t seq_lseek(struct file *file, loff_t offset, int whence);
__attribute__((format(printf, 2, 3))) void seq_printf(struct seq_file *m, const char *format, ...);
#define seq_puts(m, string) seq_printf(m, "%s", string)
struct dentry *debugfs_create_file(const char *name, umode_t mode, struct dentry *parent,
                                   void *data, const struct file_operations *fops);
#endif
